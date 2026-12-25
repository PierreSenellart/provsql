/**
 * @file CircuitFromMMap.cpp
 * @brief Build in-memory circuits from the mmap-backed store.
 *
 * Implements the free functions declared in @c CircuitFromMMap.h:
 * - @c getBooleanCircuit(): reads the mmap store (via the background
 *   worker IPC channel) and constructs a @c BooleanCircuit.
 * - @c getGenericCircuit(): same but constructs a @c GenericCircuit.
 *
 * The internal @c getCircuitFromMMap<C>() template handles the IPC
 * protocol: it sends a request through the shared-memory pipe,
 * receives a Boost-serialised circuit blob from the background worker,
 * and deserialises it into the appropriate circuit type.
 */
#include <cmath>

#include <boost/archive/binary_iarchive.hpp>
#include <boost/iostreams/device/array.hpp>
#include <boost/iostreams/stream.hpp>

#include "CircuitFromMMap.h"
#include "MMappedCircuit.h"
#include "HybridEvaluator.h"
#include "RangeCheck.h"
#include "having_semantics.hpp"
#include "semiring/BoolExpr.h"
#include "provsql_utils_cpp.h"
#include "provsql_interrupt.h"

#include <unordered_set>
#include <vector>

extern "C" {
#include "miscadmin.h"
#include "provsql_shmem.h"
#include "provsql_mmap.h"
#include "provsql_utils.h"
}

/**
 * @brief What the statement has left of @c provsql.max_memory, in bytes, for
 *        building a circuit; 0 for no limit.
 *
 * The circuit store builds and serialises the circuit in the worker, a
 * process of its own, which the budget would not see otherwise; the request
 * carries what is left of it, and the worker refuses past it (GitHub #104).
 */
static unsigned long circuit_budget()
{
  if(provsql_max_memory <= 0)
    return 0;
  const std::size_t max = (std::size_t) provsql_max_memory * 1024 * 1024;
  const std::size_t used = provsql_memory_used();
  return used >= max ? 1 : max - used;
}

/** @brief Stop at @c provsql.max_memory: the circuit to load is larger than
 *  the statement has left of it. */
[[noreturn]] static void circuit_over_budget()
{
  provsql_limit_exceeded(
    "memory-limit",
    ("the circuit to evaluate is larger than provsql.max_memory (" +
     std::to_string(provsql_max_memory) + " MB) allows").c_str(),
    "Raise provsql.max_memory (e.g., SET provsql.max_memory = '2GB'), or "
    "set it to 0 for no limit.");
  throw CircuitBudgetExceeded();   /* not reached */
}

/** @brief Stop for a cancel (or a terminate) of the statement, received
 *  while its circuit was loaded: as the evaluation loops do, by a throw
 *  that the entry point turns into PostgreSQL's own error. */
[[noreturn]] static void circuit_load_cancelled()
{
  provsql_interrupted = true;
  throw CircuitException("Interrupted");
}

#ifndef PROVSQL_INPROCESS_STORE
/**
 * @brief Read the worker's answer to a @c 'g' / @c 'j' request just sent,
 *        and release the store lock.
 *
 * @return The serialised circuit, of @p size bytes, to be freed by the
 *         caller; what stops the load (the budget, a cancel) is thrown.
 */
static char *readCircuitReply(unsigned long &size, char message_char)
{
  const bool cancelled = provsql_wait_reply();

  if(!READB(size, unsigned long))
    provsql_error("Cannot read from pipe (message type %c)", message_char);
  if(size == PROVSQL_CIRCUIT_OVER_BUDGET ||
     size == PROVSQL_CIRCUIT_CANCELLED) {
    provsql_shmem_unlock();
    if(cancelled)
      circuit_load_cancelled();
    circuit_over_budget();
  }

  char *buf = new char[size];
  if(!READB_BYTES(buf, size)) {
    provsql_shmem_unlock();
    delete [] buf;
    provsql_error("Cannot read from pipe (message type %c)", message_char);
  }
  provsql_shmem_unlock();

  if(cancelled) {
    delete [] buf;
    circuit_load_cancelled();
  }
  return buf;
}

/**
 * @brief Read and deserialise a circuit rooted at @p token from the mmap worker.
 * @tparam C           Circuit type to deserialise (@c BooleanCircuit or @c GenericCircuit).
 * @param token        UUID of the root gate to retrieve.
 * @param message_char IPC message-type byte sent to the background worker.
 * @return             Deserialised circuit of type @c C.
 */
template<typename C>
static C getCircuitFromMMap(pg_uuid_t token, char message_char)
{
  unsigned long budget = circuit_budget();

  STARTWRITEM();
  ADDWRITEM(&message_char, char);
  ADDWRITEDB();
  ADDWRITEM(&token, pg_uuid_t);
  ADDWRITEM(&budget, unsigned long);

  if(!provsql_shmem_lock_exclusive_unless_cancelled())
    circuit_load_cancelled();
  provsql_request_start();
  if(!SENDWRITEM())
    provsql_error("Cannot write to pipe (message type %c)", message_char);

  unsigned long size;
  char *buf = readCircuitReply(size, message_char);

  C c;
  try {
    provsql_check_memory();
    boost::iostreams::stream<boost::iostreams::array_source> stream(buf, size);
    boost::archive::binary_iarchive ia(stream);
    ia >> c;
  } catch(...) {
    delete [] buf;
    throw;
  }

  delete [] buf;
  provsql_check_memory();

  return c;
}
#endif

BooleanCircuit getBooleanCircuit(
  GenericCircuit &gc,
  pg_uuid_t token,
  gate_t &gate,
  std::unordered_map<gate_t, gate_t> &gc_to_bc)
{
  auto ggate = gc.getGate(uuid2string(token));
  BooleanCircuit c;
  for(gate_t u: gc.getInputs()) {
    gc_to_bc[u]=c.setGate(gc.getUUID(u), BooleanGate::IN, gc.getProb(u));
  }
  /* Only the alternatives of blocks the root reaches: the simplifier leaves
   * unreferenced copies of some, which would count twice in their block. */
  std::unordered_set<gate_t> reached;
  {
    std::vector<gate_t> todo{ggate};
    while(!todo.empty()) {
      const gate_t u = todo.back();
      todo.pop_back();
      if(reached.insert(u).second)
        for(gate_t w: gc.getWires(u))
          todo.push_back(w);
    }
  }
  for(size_t i=0; i<gc.getNbGates(); ++i) {
    auto u=static_cast<gate_t>(i);
    if(gc.getGateType(u)==gate_mulinput && reached.count(u)) {
      gc_to_bc[u]=c.setGate(gc.getUUID(u), BooleanGate::MULIN, gc.getProb(u));
      c.setInfo(gc_to_bc[u], gc.getInfos(u).first);
      c.addWire(
        gc_to_bc[u],
        gc_to_bc[gc.getWires(u)[0]]);
    }
  }
  semiring::BoolExpr semiring(c);
  provsql_having(gc, ggate, gc_to_bc, semiring);
  gate=gc.evaluate(ggate, gc_to_bc, semiring);
  propagateDNNFCertificate(gc, gc_to_bc, c);

  return c;
}

void propagateDNNFCertificate(
  const GenericCircuit &gc,
  const std::unordered_map<gate_t, gate_t> &gc_to_bc,
  BooleanCircuit &c)
{
  for(const auto &[u, b]: gc_to_bc) {
    const auto t = gc.getGateType(u);
    if((t != gate_plus && t != gate_times) ||
       gc.getInfos(u).first != DNNF_CERT_INFO)
      continue;
    const auto bt = c.getGateType(b);
    if((t == gate_plus && bt == BooleanGate::OR) ||
       (t == gate_times && bt == BooleanGate::AND))
      c.setInfo(b, DNNF_CERT_INFO);
  }
}

BooleanCircuit getBooleanCircuit(pg_uuid_t token, gate_t &gate)
{
  GenericCircuit gc = getGenericCircuit(token);
  std::unordered_map<gate_t, gate_t> gc_to_bc;
  return getBooleanCircuit(gc, token, gate, gc_to_bc);
}

/**
 * @brief Apply the universal load-time simplification passes to @p gc.
 *
 * Extracted from @c getGenericCircuit so the joint-circuit loader
 * (@c getJointCircuit) runs the same passes on its multi-root output.
 * Gated by the @c provsql.simplify_on_load GUC, identical semantics.
 */
static void applyLoadTimeSimplification(GenericCircuit &gc)
{
  /* The rows an aggregate reads no value from are set apart first: every
   * pass below, and every evaluator after them, reads an aggregate's wires
   * as contributions with a value.  Structural, so not gated. */
  gc.detachNoValueOccurrences();
  /* A comparison whose two sides are the very same gate is settled by the
   * operator alone -- and settling it true is the OR over the group's
   * k-gates, not gate_one.  It has to be decided BEFORE the folds below,
   * which would otherwise read it as a constant and lose with it the fact
   * that the group is there.  Not gated by simplify_on_load: it is a
   * structural rewrite, and leaving it undone is a wrong answer, not a
   * missed simplification. */
  provsql::runReflexiveCmpRewriter(gc);
  if (provsql_simplify_on_load) {
    provsql::runRangeCheck(gc);
    /* Fold deterministic @c gate_arith subtrees to @c gate_value
     * before @c foldSemiringIdentities (which then collapses any
     * single-wire @c gate_times / @c gate_plus wrappers around the
     * resulting @c gate_value).  Constant folding is uniformly safe
     * across consumers: a @c gate_value carries no random identity,
     * so no shared-RV coupling is decoupled by the rewrite.  Lifts
     * common parser shapes -- the @c -c::random_variable cast emits
     * @c arith(NEG, value:c) where @c value:-c would round-trip
     * identically -- into the canonical form so downstream
     * @c collectRvConstraints / @c asRvVsConstCmp recognise them. */
    /* Collapse Bernoulli mixtures whose selector is the constant
     * gate_one / gate_zero (a comparison decided above, say) to the
     * surviving arm, before constant folding.  Nothing here reads a
     * probability: a mixture over a tuple's token is left in place
     * whatever that token's probability, so the circuit every consumer
     * sees -- the displayed one included -- keeps its provenance.  The
     * probability readouts fold those too, separately
     * (applyProbabilisticSimplification). */
    provsql::foldDegenerateMixtures(gc, false);
    provsql::runConstantFold(gc);
    gc.foldSemiringIdentities();
  }
  /* Class-gated simplification, independent of simplify_on_load
   * (dropping the universal passes does not drop these).  Under the
   * 'boolean' provenance class the full rule set applies
   * (times-idempotence and times-absorbs-plus included); under
   * 'absorptive', only the rules sound in every absorptive semiring
   * (plus-idempotence, plus-with-one absorber, plus-absorbs-times).
   * Each rule application marks the gate in the matching in-memory
   * side-band set, the load-time signal to the evaluator that
   * semirings outside the rule's class must refuse. */
  if (provsql_boolean_provenance) {
    gc.foldBooleanIdentities();
  } else if (provsql_absorptive_provenance) {
    gc.foldAbsorptiveIdentities();
  }
}

void applyProbabilisticSimplification(GenericCircuit &gc)
{
  if (!provsql_simplify_on_load)
    return;
  /* A mixture whose selector is certain by the probabilities of its
   * inputs (every one 1 or 0, the default 1 of a tuple no probability
   * has been written on included) reads as its surviving arm in every
   * world, so the readouts, which already depend on probabilities, may
   * fold it; the same constant folding as at load time then reduces,
   * e.g., avg's count over certain tuples to a gate_value. */
  if (provsql::foldDegenerateMixtures(gc, true) > 0) {
    provsql::runConstantFold(gc);
    gc.foldSemiringIdentities();
  }
}

GenericCircuit getGenericCircuit(pg_uuid_t token)
{
#ifdef PROVSQL_INPROCESS_STORE
  GenericCircuit gc;
  try {
    gc = provsql_inproc_generic_circuit(token, circuit_budget());
  } catch(const CircuitBudgetExceeded &) {
    circuit_over_budget();
  } catch(const CircuitCancelled &) {
    circuit_load_cancelled();
  }
#else
  GenericCircuit gc = getCircuitFromMMap<GenericCircuit>(token, 'g');
#endif

  /* Apply universal cmp-resolution passes (currently RangeCheck) at
   * load time so every downstream consumer -- semiring evaluators,
   * MC, view_circuit, PROV export -- sees the simplified circuit.
   * Each pass replaces decided gate_cmps with Bernoulli gate_input
   * gates with probability 0 or 1 via
   * GenericCircuit::resolveCmpToBernoulli; the rewrite is uniform
   * across semirings (gate_zero / gate_one are the additive /
   * multiplicative identities in any semiring) so a single sweep
   * here is correct for every later evaluator.
   *
   * Gated by the provsql.simplify_on_load GUC so users debugging
   * raw circuit structure can opt out. */
  applyLoadTimeSimplification(gc);

  return gc;
}

/**
 * @brief IPC: ship a 'j' (joint) request to the mmap worker and
 *        deserialise the returned @c GenericCircuit.
 *
 * Mirrors @c getCircuitFromMMap but writes the multi-root payload
 * the worker's @c 'j' handler expects: <tt>'j' Oid nb_roots {pg_uuid_t}*</tt>.
 * The response shape is identical to @c 'g' -- @c unsigned @c long
 * size prefix followed by a Boost-serialised @c GenericCircuit.
 */
static GenericCircuit getJointCircuitFromMMap(
    const std::vector<pg_uuid_t> &tokens)
{
#ifdef PROVSQL_INPROCESS_STORE
  try {
    return provsql_inproc_joint_circuit(tokens, circuit_budget());
  } catch(const CircuitBudgetExceeded &) {
    circuit_over_budget();
  } catch(const CircuitCancelled &) {
    circuit_load_cancelled();
  }
#else
  char message_char = 'j';
  unsigned nb_roots = static_cast<unsigned>(tokens.size());
  STARTWRITEM();
  ADDWRITEM(&message_char, char);
  ADDWRITEDB();
  ADDWRITEM(&nb_roots, unsigned);
  for(const pg_uuid_t &t : tokens)
    ADDWRITEM(&t, pg_uuid_t);
  unsigned long budget = circuit_budget();
  ADDWRITEM(&budget, unsigned long);

  if(!provsql_shmem_lock_exclusive_unless_cancelled())
    circuit_load_cancelled();
  provsql_request_start();
  if(!SENDWRITEM())
    provsql_error("Cannot write to pipe (message type j)");

  unsigned long size;
  char *buf = readCircuitReply(size, message_char);

  GenericCircuit c;
  try {
    provsql_check_memory();
    boost::iostreams::stream<boost::iostreams::array_source> stream(buf, size);
    boost::archive::binary_iarchive ia(stream);
    ia >> c;
  } catch(...) {
    delete [] buf;
    throw;
  }

  delete [] buf;
  provsql_check_memory();

  return c;
#endif /* PROVSQL_INPROCESS_STORE */
}

FormulaRegions getFormulaRegions(const std::vector<FormulaRequest> &requests,
                                 unsigned long cap, unsigned long wide_cap)
{
  FormulaRegions r;
#ifdef PROVSQL_INPROCESS_STORE
  r = provsql_inproc_formula_regions(requests, cap, wide_cap);
#else
  char message_char = 'F';
  unsigned nb = static_cast<unsigned>(requests.size());
  STARTWRITEM();
  ADDWRITEM(&message_char, char);
  ADDWRITEDB();
  ADDWRITEM(&cap, unsigned long);
  ADDWRITEM(&wide_cap, unsigned long);
  ADDWRITEM(&nb, unsigned);
  for(const auto &q : requests) {
    ADDWRITEM(&q.gate, pg_uuid_t);
    ADDWRITEM(&q.from, unsigned long);
    ADDWRITEM(&q.count, unsigned long);
  }

  if(!provsql_shmem_lock_exclusive_unless_cancelled())
    circuit_load_cancelled();
  provsql_request_start();
  if(!SENDWRITEM())
    provsql_error("Cannot write to pipe (message type F)");

  const bool cancelled = provsql_wait_reply();
  unsigned long size;
  if(!READB(size, unsigned long))
    provsql_error("Cannot read from pipe (message type F)");
  char *buf = new char[size];
  if(!READB_BYTES(buf, size)) {
    provsql_shmem_unlock();
    delete [] buf;
    provsql_error("Cannot read from pipe (message type F)");
  }
  provsql_shmem_unlock();
  if(cancelled) {
    delete [] buf;
    circuit_load_cancelled();
  }

  try {
    provsql_check_memory();
    boost::iostreams::stream<boost::iostreams::array_source> stream(buf, size);
    boost::archive::binary_iarchive ia(stream);
    ia >> r;
  } catch(...) {
    delete [] buf;
    throw;
  }
  delete [] buf;
#endif

  applyLoadTimeSimplification(r.circuit);
  return r;
}

GenericCircuit getJointCircuit(
  const std::vector<pg_uuid_t> &tokens,
  std::vector<gate_t> &gates)
{
  GenericCircuit gc = getJointCircuitFromMMap(tokens);

  applyLoadTimeSimplification(gc);
  /* Every caller of the joint loader reads a distribution or a
   * probability (moments, quantiles, support, samples, histograms,
   * covariance, information measures), never the displayed circuit. */
  applyProbabilisticSimplification(gc);

  /* Resolve the gate_t for the roots AFTER simplification.  The
   * passes mutate gate types in place but never delete gates, so the
   * UUID-to-gate_t map (and therefore @c getGate) stays valid. */
  gates.resize(tokens.size());
  for(std::size_t i = 0; i < tokens.size(); ++i)
    gates[i] = gc.getGate(uuid2string(tokens[i]));

  return gc;
}

GenericCircuit getJointCircuit(
  pg_uuid_t root_token,
  pg_uuid_t event_token,
  gate_t &root_gate,
  gate_t &event_gate)
{
  std::vector<gate_t> gates;
  GenericCircuit gc =
    getJointCircuit(std::vector<pg_uuid_t>{root_token, event_token}, gates);
  root_gate  = gates[0];
  event_gate = gates[1];
  return gc;
}
