/**
 * @file DTree.cpp
 * @brief Implementation of the d-tree anytime interval-bounds engine.
 */
#include <algorithm>
#include <chrono>
#include <optional>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

// Keep the Boost-including headers ahead of the PostgreSQL block: port.h
// #defines snprintf to pg_snprintf, which breaks Boost headers (>= 1.79)
// whose inline code calls std::snprintf (boost/assert/source_location.hpp).
#include "BooleanCircuit.h"
#include "DTree.h"

extern "C" {
#include "provsql_utils.h" // provsql_interrupted
#include "miscadmin.h"     // check_stack_depth
}
#include "provsql_interrupt.h" // provsql_poll_interrupt

namespace provsql {

namespace {

using Clauses = std::vector<std::set<gate_t> >;

/**
 * @brief Order-sensitive hash of a @e canonical clause set.
 *
 * The memo only ever sees clause sets that @c recurse has already
 * subsumption-reduced and sorted, so two logically equal residual DNFs have an
 * identical @c Clauses representation (same clause order, each clause a sorted
 * @c std::set) and therefore hash identically.  Collisions fall back to the
 * vector/set @c operator== the @c unordered_map applies, so the hash needs only
 * to be well-distributed, not perfect -- the lookup stays exact.  This avoids
 * a @c std::map whose @c O(log n) lookups would each run a lexicographic
 * compare over @c vector<set<gate_t>> (a costly per-node key operation);
 * the hash makes lookups average @c O(clause-set size).
 */
struct ClausesHash {
  std::size_t operator()(const Clauses &cls) const
  {
    std::size_t h = 1469598103934665603ull; // FNV-1a offset basis
    std::hash<gate_t> gh;
    for(const auto &cl : cls) {
      std::size_t ch = 1099511628211ull;    // per-clause FNV prime seed
      for(gate_t v : cl)
        ch = ch * 31u + gh(v);
      // boost::hash_combine-style mix so clause order matters and the
      // per-clause hashes do not simply XOR-cancel.
      h ^= ch + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    }
    return h;
  }
};

/**
 * @brief Shared recursion state: the circuit and the subproblem memo.
 *
 * The memo turns the Shannon/independence recursion from a tree into a shared
 * DAG: distinct paths that reach the same residual DNF (very common on path- and
 * cycle-shaped lineage) are computed once.  Without it the recursion is
 * exponential even on bounded treewidth; with it, the number of distinct
 * residual clause sets is polynomial there, matching the paper's tractable-query
 * behaviour.
 *
 * The key is the @e canonical clause set (subsumption-reduced, then sorted), and
 * the value is the subproblem's @b exact probability.  An entry is therefore
 * sound to reuse for @e any request (an exact value satisfies any width target),
 * but it is only ever WRITTEN on an exact request (@c max_width == 0), where the
 * whole recursion is exact -- an early-stopped interval is budget-dependent and
 * must not be cached.  Hashed (@c ClausesHash) for average-constant lookup.
 */
struct DTreeContext {
  const BooleanCircuit &c;
  std::unordered_map<Clauses, double, ClausesHash> memo;
  // Speculative-execution budget: count subproblems (recursion entries) and bail
  // when they exceed @c budget, so the chooser re-ranks the d-tree at a higher
  // cost and tries the next method.  @c budget == 0 means unbounded.  Deterministic (a function
  // of the circuit), so the chosen method is reproducible.
  unsigned long steps = 0;
  unsigned long budget = 0;
  // Wall-clock backstop to the step budget (see dtreeBounds); unset = none.
  std::optional<std::chrono::steady_clock::time_point> deadline;
};

/// Probability that a block takes none of the alternatives whose probabilities
/// add up to @p total; 0 within rounding errors.
double residualProbability(double total)
{
  const double rest = 1. - total;
  return rest > 1e-14 ? rest : 0.;
}

/** Throw past the step budget, or (checked every 256 steps) past the
 *  wall-clock deadline of @p ctx. */
template<typename Ctx>
void checkBudget(const Ctx &ctx)
{
  if(ctx.budget && ctx.steps > ctx.budget)
    throw CircuitException("d-tree: cost budget exceeded");
  if(ctx.deadline && (ctx.steps & 255) == 0
     && std::chrono::steady_clock::now() > *ctx.deadline)
    throw CircuitException("d-tree: time budget exceeded");
}

/** The deadline @p budget_ms from now, or none for 0. */
std::optional<std::chrono::steady_clock::time_point> deadlineIn(double budget_ms)
{
  if(budget_ms <= 0.)
    return std::nullopt;
  return std::chrono::steady_clock::now()
         + std::chrono::microseconds(static_cast<long long>(budget_ms * 1000.));
}

/**
 * @brief Drop subsumed clauses from a monotone DNF.
 *
 * For a monotone DNF a clause is the conjunction of its (positive) literals, so
 * if clause @c A is a subset of clause @c B then @c B implies @c A and
 * @c A∨B ≡ A: the superset @c B is redundant.  Keeping only the minimal clauses
 * (and a single copy of duplicates) preserves the function and shrinks the work
 * Shannon expansion generates.  @c O(m^2) set-inclusion tests.
 */
void removeSubsumed(Clauses &clauses)
{
  // Ascending size, so a subsumer (subset) is always considered before any
  // clause it could subsume.
  std::sort(clauses.begin(), clauses.end(),
            [](const std::set<gate_t> &a, const std::set<gate_t> &b) {
              return a.size() < b.size();
            });
  Clauses kept;
  kept.reserve(clauses.size());
  for(auto &c : clauses) {
    bool subsumed = false;
    for(const auto &k : kept)
      // k ⊆ c  (k has size <= c by the sort), so c is subsumed by k.
      if(std::includes(c.begin(), c.end(), k.begin(), k.end())) {
        subsumed = true;
        break;
      }
    if(!subsumed)
      kept.push_back(std::move(c));
  }
  clauses = std::move(kept);
}

/**
 * @brief Partition a DNF into independent-or components.
 *
 * Two clauses are connected when their supports share a variable (an input
 * leaf, or a block of which each has an alternative); the
 * connected components are sub-DNFs over disjoint variable sets, so the whole
 * DNF is their independent disjunction.  A single component means the
 * disjunction does not split here.  Union-find over the clause/variable
 * incidence, @c O(m·avg-clause·α).
 */
std::vector<Clauses> components(const BooleanCircuit &c, const Clauses &clauses)
{
  const size_t m = clauses.size();
  std::vector<size_t> parent(m);
  for(size_t i = 0; i < m; ++i)
    parent[i] = i;
  std::function<size_t(size_t)> find = [&](size_t x) {
    while(parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  };
  std::unordered_map<gate_t, size_t> owner; // first clause carrying a variable
  for(size_t i = 0; i < m; ++i)
    for(gate_t leaf : clauses[i]) {
      const gate_t v = c.getVariable(leaf);
      auto it = owner.find(v);
      if(it == owner.end())
        owner.emplace(v, i);
      else
        parent[find(i)] = find(it->second);
    }
  // Group clauses by component root, keeping a deterministic order.
  std::map<size_t, Clauses> groups;
  for(size_t i = 0; i < m; ++i)
    groups[find(i)].push_back(clauses[i]);
  std::vector<Clauses> out;
  out.reserve(groups.size());
  for(auto &kv : groups)
    out.push_back(std::move(kv.second));
  return out;
}

/// The variable (input leaf or block) appearing in the most clauses (ties broken
/// by smallest gate id for reproducibility) -- the Shannon-expansion pivot.
gate_t mostFrequentVar(const BooleanCircuit &c, const Clauses &clauses)
{
  std::map<gate_t, size_t> freq; // ordered for a deterministic tie-break
  // No clause has two alternatives of the same block.
  for(const auto &cl : clauses)
    for(gate_t leaf : cl)
      ++freq[c.getVariable(leaf)];
  gate_t best{};
  size_t best_count = 0;
  bool found = false;
  for(const auto &kv : freq)
    if(!found || kv.second > best_count) { // strict '>' keeps the smallest id
      best = kv.first;
      best_count = kv.second;
      found = true;
    }
  return best;
}

DTreeInterval recurse(DTreeContext &ctx, Clauses clauses, double max_width)
{
  check_stack_depth();
  provsql_poll_interrupt();
  ++ctx.steps;
  checkBudget(ctx);

  if(clauses.empty())
    return {0., 0.}; // empty disjunction is false
  for(const auto &cl : clauses)
    if(cl.empty())
      return {1., 1.}; // a clause with no literals is true, so the DNF is true

  // Canonicalise (subsumption-reduce, then sort) so equivalent residual DNFs
  // share a memo key.
  removeSubsumed(clauses);
  std::sort(clauses.begin(), clauses.end());

  // An exact request keeps max_width == 0 through every decomposition (the ⊗
  // split passes 0/k = 0, ⊕ passes it unchanged), so the whole recursion is
  // exact and every result is cacheable; an approximate request never writes.
  const bool exact = (max_width <= 0.);
  if(exact) {
    const auto it = ctx.memo.find(clauses);
    if(it != ctx.memo.end())
      return {it->second, it->second};
  }

  // Cheap certified interval; stop as soon as it is narrow enough.
  double L, U;
  ctx.c.dnfBounds(clauses, L, U);
  if(U - L <= max_width) {
    if(exact)
      ctx.memo.emplace(clauses, L); // independent leaf: L == U, exact
    return {L, U};
  }

  DTreeInterval res;
  // Independent-or: recurse on each component with a 1/k share of the budget
  // (the OR width is at most the sum of component widths) and combine.
  std::vector<Clauses> comps = components(ctx.c, clauses);
  if(comps.size() > 1) {
    double prod_lower = 1., prod_upper = 1.;
    const double sub_width = max_width / static_cast<double>(comps.size());
    for(auto &comp : comps) {
      DTreeInterval r = recurse(ctx, std::move(comp), sub_width);
      prod_lower *= (1. - r.lower);
      prod_upper *= (1. - r.upper);
    }
    res = {1. - prod_lower, 1. - prod_upper};
  } else {
    // Shannon expansion on the most frequent variable x, which is an input, true
    // or false, or a block, taking one of its alternatives or none:
    // Pr = sum_v Pr[x=v]·Pr[Phi|x=v].  For a monotone DNF, the cofactor on x=v
    // has every clause with v, stripped of it (the literal is satisfied), and
    // every clause without x, unchanged; those that need another value of x are
    // false.  All the values no clause mentions (x false, for an input) leave
    // the clauses without x only, so they share a branch.  The same width
    // budget passes to all branches (the mixture width is at most the largest
    // branch's).
    const gate_t x = mostFrequentVar(ctx.c, clauses);
    std::map<gate_t, Clauses> with; // value of x -> clauses that need it, stripped
    Clauses without;
    for(const auto &cl : clauses) {
      const auto leaf = std::find_if(cl.begin(), cl.end(), [&](gate_t v) {
        return ctx.c.getVariable(v) == x;
      });
      if(leaf == cl.end())
        without.push_back(cl);
      else {
        std::set<gate_t> reduced = cl;
        reduced.erase(*leaf);
        with[*leaf].push_back(std::move(reduced));
      }
    }
    double total = 0.;
    res = {0., 0.};
    const auto branch = [&](double p, Clauses cofactor) {
      const DTreeInterval r = recurse(ctx, std::move(cofactor), max_width);
      res.lower += p * r.lower;
      res.upper += p * r.upper;
    };
    for(auto &[value, cofactor] : with) {
      const double p = ctx.c.getProb(value);
      total += p;
      cofactor.insert(cofactor.end(), without.begin(), without.end());
      branch(p, std::move(cofactor));
    }
    if(const double rest = residualProbability(total); rest > 0.)
      branch(rest, std::move(without));
  }

  if(exact)
    ctx.memo.emplace(clauses, res.lower); // exact (res.lower == res.upper)
  return res;
}

} // namespace

DTreeInterval dtreeBounds(const BooleanCircuit &c, Clauses clauses,
                          double max_width, unsigned long budget,
                          unsigned long *steps_out, double budget_ms)
{
  DTreeContext ctx{c, {}};
  ctx.budget = budget;
  ctx.deadline = deadlineIn(budget_ms);
  DTreeInterval r = recurse(ctx, std::move(clauses), max_width);
  if(steps_out)
    *steps_out = ctx.steps;
  return r;
}

// ===========================================================================
// General-circuit d-tree: the same anytime engine on the BooleanCircuit DAG
// (AND / OR / NOT / IN / MULIN), so it drops the monotone-DNF shape restriction.
// ===========================================================================

namespace {

/// Value given to each assigned variable: for an input, itself if it is true; for
/// a multivalued block, the alternative it takes.  kNoValue stands for false, or
/// for any alternative the subproblem does not mention.
using Assignment = std::unordered_map<gate_t, gate_t>;
constexpr gate_t kNoValue{std::numeric_limits<std::underlying_type<gate_t>::type>::max()};

/// Static cone of genuine variable inputs (probability strictly in (0,1)); the
/// memo + the recursion state for the general-circuit d-tree.
struct GenContext {
  const BooleanCircuit &c;
  std::unordered_map<gate_t, std::set<gate_t> > footprint;
  std::unordered_map<std::string, double> exactMemo; // exact subproblem values
  // Speculative-execution budget (see DTreeContext): subproblem count + cap.
  unsigned long steps = 0;
  unsigned long budget = 0;
  std::optional<std::chrono::steady_clock::time_point> deadline;
  // Truth values and bounds under the current assignment, indexed by gate: an
  // entry holds if its pass is that of the last newPass(), called whenever the
  // assignment may have changed.  Without them, a gate is visited once per path
  // that leads to it, exponentially many in a circuit with sharing.
  unsigned long pass = 0;
  std::vector<std::pair<unsigned long, bool> > truth = {};
  std::vector<std::pair<unsigned long, DTreeInterval> > bound = {};
  const bool multivalued = c.hasMultivaluedGates();

  /// The variable of leaf @p v: its block if it is a multivalued input.
  gate_t variableOf(gate_t v) const {
    return multivalued ? c.getVariable(v) : v;
  }
};

/// Forget the truth values and bounds of @p ctx.
void newPass(GenContext &ctx)
{
  if(ctx.truth.empty()) {
    ctx.truth.resize(ctx.c.getNbGates());
    ctx.bound.resize(ctx.c.getNbGates());
  }
  ++ctx.pass;
}

inline unsigned long gid(gate_t g)
{
  return static_cast<unsigned long>(
    static_cast<std::underlying_type<gate_t>::type>(g));
}

/// Variable-input cone of @p g (inputs with probability in (0,1)).  Constant
/// inputs (probability 0 / 1) carry no variable and are dropped.  A multivalued
/// input is a leaf like another; BooleanCircuit::getVariable() gives its block.
/// unordered_map references survive rehash, so holding a child's reference while
/// inserting the parent is safe.
const std::set<gate_t> &footprintOf(GenContext &ctx, gate_t g)
{
  auto it = ctx.footprint.find(g);
  if(it != ctx.footprint.end())
    return it->second;
  /* One cone per gate: on a large circuit whose gates read many inputs (that
   * of a recursion on cyclic data, for one), this is quadratic in time and
   * memory, so stay interruptible and within provsql.max_memory. */
  provsql_poll_interrupt();
  std::set<gate_t> s;
  switch(ctx.c.getGateType(g)) {
  case BooleanGate::IN:
  case BooleanGate::MULIN: {
    const double p = ctx.c.getProb(g);
    if(p > 0.0 && p < 1.0)
      s.insert(g);
    break;
  }
  case BooleanGate::AND:
  case BooleanGate::OR:
  case BooleanGate::NOT:
    for(gate_t ch : ctx.c.getWires(g)) {
      const auto &cs = footprintOf(ctx, ch);
      s.insert(cs.begin(), cs.end());
    }
    break;
  default: // MULVAR / UNDETERMINED
    throw CircuitException("d-tree: unsupported gate in footprintOf");
  }
  return ctx.footprint.emplace(g, std::move(s)).first->second;
}

/// Whether the variable of leaf @p v is assigned by @p A.
bool assigned(const GenContext &ctx, gate_t v, const Assignment &A)
{
  return A.find(ctx.variableOf(v)) != A.end();
}

/// Whether every variable in @p g's cone is assigned by @p A (so @p g has a
/// definite truth value).
bool determined(GenContext &ctx, gate_t g, const Assignment &A)
{
  for(gate_t v : footprintOf(ctx, g))
    if(!assigned(ctx, v, A))
      return false;
  return true;
}

/// Truth value of a fully-determined gate under @p A, which has not changed
/// since the last newPass().
bool evalDet(GenContext &ctx, gate_t g, const Assignment &A)
{
  auto &memo = ctx.truth[gid(g)];
  if(memo.first == ctx.pass)
    return memo.second;
  provsql_poll_interrupt();
  bool v;
  switch(ctx.c.getGateType(g)) {
  case BooleanGate::IN:
  case BooleanGate::MULIN: {
    auto it = A.find(ctx.variableOf(g));
    v = it != A.end() ? it->second == g
                      : ctx.c.getProb(g) >= 1.0; // a constant input (prob 0 or 1)
    break;
  }
  case BooleanGate::NOT:
    v = !evalDet(ctx, ctx.c.getWires(g)[0], A);
    break;
  case BooleanGate::AND:
    v = true;
    for(gate_t ch : ctx.c.getWires(g))
      if(!evalDet(ctx, ch, A)) {
        v = false;
        break;
      }
    break;
  case BooleanGate::OR:
    v = false;
    for(gate_t ch : ctx.c.getWires(g))
      if(evalDet(ctx, ch, A)) {
        v = true;
        break;
      }
    break;
  default:
    throw CircuitException("d-tree: unsupported gate in evalDet");
  }
  memo = {ctx.pass, v};
  return v;
}

/// Partition @p live into groups whose sets of free variables are pairwise
/// disjoint (independent sub-formulas), preserving a deterministic order.
std::vector<std::vector<gate_t> > genComponents(
  GenContext &ctx, const std::vector<gate_t> &live, const Assignment &A)
{
  const size_t m = live.size();
  std::vector<size_t> parent(m);
  for(size_t i = 0; i < m; ++i)
    parent[i] = i;
  std::function<size_t(size_t)> find = [&](size_t x) {
    while(parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
    return x;
  };
  std::unordered_map<gate_t, size_t> owner; // first live index carrying a free var
  for(size_t i = 0; i < m; ++i)
    for(gate_t leaf : footprintOf(ctx, live[i])) {
      const gate_t v = ctx.variableOf(leaf);
      if(A.find(v) != A.end())
        continue; // assigned: not a shared free variable
      auto it = owner.find(v);
      if(it == owner.end())
        owner.emplace(v, i);
      else
        parent[find(i)] = find(it->second);
    }
  std::map<size_t, std::vector<gate_t> > groups;
  for(size_t i = 0; i < m; ++i)
    groups[find(i)].push_back(live[i]);
  std::vector<std::vector<gate_t> > out;
  out.reserve(groups.size());
  for(auto &kv : groups)
    out.push_back(std::move(kv.second));
  return out;
}

/// The free variable (input or block) shared by the most members of @p live (ties -> smallest
/// gate id), the Shannon-expansion pivot.
gate_t genPivot(GenContext &ctx, const std::vector<gate_t> &live,
                const Assignment &A)
{
  // Number of members with the variable, and the last one counted: a member may
  // have several alternatives of a block.  Ordered for a deterministic tie-break.
  std::map<gate_t, std::pair<size_t, size_t> > freq;
  for(size_t i = 0; i < live.size(); ++i)
    for(gate_t leaf : footprintOf(ctx, live[i])) {
      const gate_t v = ctx.variableOf(leaf);
      if(A.find(v) != A.end())
        continue;
      auto &[count, last] = freq[v];
      if(last != i + 1) {
        ++count;
        last = i + 1;
      }
    }
  gate_t best{};
  size_t best_count = 0;
  bool found = false;
  for(const auto &kv : freq)
    if(!found || kv.second.first > best_count) {
      best = kv.first;
      best_count = kv.second.first;
      found = true;
    }
  return best;
}

/// Cheap sound interval of @p g under @p A, which has not changed since the last
/// newPass().
DTreeInterval genBound(GenContext &ctx, gate_t g, const Assignment &A);

/// Cheap sound interval of @c op over @p children under @p A: independent
/// components compose exactly; within a component AND uses a Bonferroni lower /
/// min upper and OR a max lower / union upper.  Generalises @c dnfBounds.
DTreeInterval genBoundGroup(GenContext &ctx, BooleanGate op,
                            const std::vector<gate_t> &children,
                            const Assignment &A)
{
  auto comps = genComponents(ctx, children, A);
  double L = (op == BooleanGate::AND) ? 1.0 : 1.0; // AND: prod L; OR: prod (1-L)
  double U = 1.0;
  for(const auto &comp : comps) {
    double gL, gU;
    if(comp.size() == 1) {
      DTreeInterval b = genBound(ctx, comp[0], A);
      gL = b.lower;
      gU = b.upper;
    } else if(op == BooleanGate::AND) {
      double sumL = 0.0;
      gU = 1.0;
      for(gate_t c : comp) {
        DTreeInterval b = genBound(ctx, c, A);
        sumL += b.lower;
        gU = std::min(gU, b.upper);
      }
      gL = sumL - (static_cast<double>(comp.size()) - 1.0); // Bonferroni
      if(gL < 0.0) gL = 0.0;
    } else { // OR
      double sumU = 0.0;
      gL = 0.0;
      for(gate_t c : comp) {
        DTreeInterval b = genBound(ctx, c, A);
        sumU += b.upper;
        gL = std::max(gL, b.lower);
      }
      gU = (sumU > 1.0) ? 1.0 : sumU; // union bound
    }
    if(op == BooleanGate::AND) { L *= gL; U *= gU; }
    else { L *= (1.0 - gL); U *= (1.0 - gU); }
  }
  if(op == BooleanGate::AND)
    return {L, U};
  return {1.0 - L, 1.0 - U};
}

DTreeInterval genBound(GenContext &ctx, gate_t g, const Assignment &A)
{
  auto &memo = ctx.bound[gid(g)];
  if(memo.first == ctx.pass)
    return memo.second;
  provsql_poll_interrupt();
  DTreeInterval res;
  switch(ctx.c.getGateType(g)) {
  case BooleanGate::IN:
  case BooleanGate::MULIN: {
    auto it = A.find(ctx.variableOf(g));
    double p = it != A.end() ? (it->second == g ? 1.0 : 0.0) : ctx.c.getProb(g);
    if(p < 0.0) p = 0.0;
    if(p > 1.0) p = 1.0;
    res = {p, p};
    break;
  }
  case BooleanGate::NOT: {
    DTreeInterval b = genBound(ctx, ctx.c.getWires(g)[0], A);
    res = {1.0 - b.upper, 1.0 - b.lower};
    break;
  }
  case BooleanGate::AND:
  case BooleanGate::OR:
    res = genBoundGroup(ctx, ctx.c.getGateType(g), ctx.c.getWires(g), A);
    break;
  default:
    throw CircuitException("d-tree: unsupported gate in genBound");
  }
  memo = {ctx.pass, res};
  return res;
}

/// Key identifying an exact subproblem: the (op, child set, assignment over the
/// children's footprint) it depends on.  @p single distinguishes a one-gate
/// problem from a group with the same id.
std::string exactKey(GenContext &ctx, char tag, BooleanGate op,
                     const std::vector<gate_t> &gates, const Assignment &A)
{
  std::string k(1, tag);
  k += (op == BooleanGate::AND) ? 'A' : 'O';
  std::set<gate_t> footunion;
  for(gate_t g : gates) {
    k += ':';
    k += std::to_string(gid(g));
    const auto &fp = footprintOf(ctx, g);
    footunion.insert(fp.begin(), fp.end());
  }
  k += '|';
  for(gate_t v : footunion) { // std::set: ascending, canonical
    // By leaf, so that a block's alternatives that the gates do not mention
    // give the same key.
    auto it = A.find(ctx.variableOf(v));
    if(it != A.end()) {
      k += std::to_string(gid(v));
      k += it->second == v ? '=' : '#';
    }
  }
  return k;
}

DTreeInterval genRefineGroup(GenContext &ctx, BooleanGate op,
                             const std::vector<gate_t> &children,
                             Assignment &A, double w);

DTreeInterval genRefine(GenContext &ctx, gate_t g, Assignment &A, double w)
{
  check_stack_depth();
  provsql_poll_interrupt();
  ++ctx.steps;
  checkBudget(ctx);
  newPass(ctx);

  if(determined(ctx, g, A)) {
    double v = evalDet(ctx, g, A) ? 1.0 : 0.0;
    return {v, v};
  }
  if(w > 0.0) {
    DTreeInterval b = genBound(ctx, g, A);
    if(b.upper - b.lower <= w)
      return b;
  }
  switch(ctx.c.getGateType(g)) {
  case BooleanGate::NOT: {
    DTreeInterval r = genRefine(ctx, ctx.c.getWires(g)[0], A, w);
    return {1.0 - r.upper, 1.0 - r.lower};
  }
  case BooleanGate::IN:
  case BooleanGate::MULIN: {
    const double p = ctx.c.getProb(g); // a single free variable
    return {p, p};
  }
  case BooleanGate::AND:
  case BooleanGate::OR:
    return genRefineGroup(ctx, ctx.c.getGateType(g), ctx.c.getWires(g), A, w);
  default:
    throw CircuitException("d-tree: unsupported gate in genRefine");
  }
}

DTreeInterval genRefineGroup(GenContext &ctx, BooleanGate op,
                             const std::vector<gate_t> &children,
                             Assignment &A, double w)
{
  check_stack_depth();
  provsql_poll_interrupt();
  ++ctx.steps;
  checkBudget(ctx);

  newPass(ctx);

  // Drop children fixed by A (and short-circuit on an absorbing one).
  std::vector<gate_t> live;
  live.reserve(children.size());
  for(gate_t c : children) {
    if(determined(ctx, c, A)) {
      bool v = evalDet(ctx, c, A);
      if(op == BooleanGate::AND && !v) return {0.0, 0.0};
      if(op == BooleanGate::OR && v) return {1.0, 1.0};
      // AND-true / OR-false: the identity, drop it
    } else {
      live.push_back(c);
    }
  }
  if(live.empty())
    return (op == BooleanGate::AND) ? DTreeInterval{1.0, 1.0}
                                    : DTreeInterval{0.0, 0.0};

  const bool exact = (w <= 0.0);
  std::sort(live.begin(), live.end());
  std::string key;
  if(exact) {
    key = exactKey(ctx, 'G', op, live, A);
    auto it = ctx.exactMemo.find(key);
    if(it != ctx.exactMemo.end())
      return {it->second, it->second};
  }

  DTreeInterval res;
  auto comps = genComponents(ctx, live, A);
  if(comps.size() > 1) {
    const double w_sub = w / static_cast<double>(comps.size());
    double L = 1.0, U = 1.0; // AND: prod; OR: prod of (1-.)
    for(auto &comp : comps) {
      DTreeInterval r = genRefineGroup(ctx, op, comp, A, w_sub);
      if(op == BooleanGate::AND) { L *= r.lower; U *= r.upper; }
      else { L *= (1.0 - r.lower); U *= (1.0 - r.upper); }
    }
    res = (op == BooleanGate::AND) ? DTreeInterval{L, U}
                                   : DTreeInterval{1.0 - L, 1.0 - U};
  } else if(live.size() == 1) {
    res = genRefine(ctx, live[0], A, w);
  } else {
    if(w > 0.0) {
      DTreeInterval b = genBoundGroup(ctx, op, live, A);
      if(b.upper - b.lower <= w)
        return b; // approximate: do not memoise an early-stopped interval
    }
    // Shannon expansion on x: a branch for each value the children mention (x
    // true, or an alternative of block x), and one for all the others.
    const gate_t x = genPivot(ctx, live, A);
    std::set<gate_t> values;
    for(gate_t c : live)
      for(gate_t v : footprintOf(ctx, c))
        if(ctx.variableOf(v) == x)
          values.insert(v);
    double total = 0.;
    res = {0., 0.};
    const auto branch = [&](double p, gate_t value) {
      A[x] = value;
      const DTreeInterval r = genRefineGroup(ctx, op, live, A, w);
      res.lower += p * r.lower;
      res.upper += p * r.upper;
    };
    for(gate_t v : values) {
      const double p = ctx.c.getProb(v);
      total += p;
      branch(p, v);
    }
    if(const double rest = residualProbability(total); rest > 0.)
      branch(rest, kNoValue);
    A.erase(x);
  }

  if(exact)
    ctx.exactMemo.emplace(key, res.lower); // exact: lower == upper
  return res;
}

} // namespace

DTreeInterval dtreeBoundsCircuit(const BooleanCircuit &c, gate_t root,
                                 double max_width, unsigned long budget,
                                 unsigned long *steps_out, double budget_ms)
{
  GenContext ctx{c, {}, {}};
  ctx.budget = budget;
  ctx.deadline = deadlineIn(budget_ms);
  Assignment A;
  DTreeInterval r = genRefine(ctx, root, A, max_width);
  if(steps_out)
    *steps_out = ctx.steps;
  return r;
}

} // namespace provsql
