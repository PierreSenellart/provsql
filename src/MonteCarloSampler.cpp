/**
 * @file MonteCarloSampler.cpp
 * @brief Implementation of the RV-aware Monte Carlo sampler.
 */
#include "MonteCarloSampler.h"
#include "Aggregation.h"
#include "RandomVariable.h"
#include "distributions/Distribution.h"  // makeDistribution -> per-family sample()
#include "RangeCheck.h"        // collectRvConstraints
#include "Circuit.hpp"         // Circuit<>::getUUID, used on the circuit
#include "provsql_interrupt.h"  // provsql_poll_interrupt

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <stack>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace provsql {

std::mt19937_64 seedRng()
{
  std::mt19937_64 rng;
  if(provsql_monte_carlo_seed != -1) {
    rng.seed(static_cast<uint64_t>(provsql_monte_carlo_seed));
  } else {
    std::random_device rd;
    rng.seed((static_cast<uint64_t>(rd()) << 32) | rd());
  }
  return rng;
}

namespace {

/** @brief A comparison in this world: not true where a side has no value
 *  (SQL's NULL), and in PostgreSQL's order of floats (NaN equal to NaN and
 *  above every number) where both have one. */
bool applyCmp(std::optional<double> lo, ComparisonOperator op,
              std::optional<double> ro)
{
  if(!lo || !ro) return false;
  const double l = *lo, r = *ro;
  const bool lt = sql_less(l, r), gt = sql_less(r, l);
  switch(op) {
    case ComparisonOperator::LT: return lt;
    case ComparisonOperator::LE: return !gt;
    case ComparisonOperator::EQ: return !lt && !gt;
    case ComparisonOperator::NE: return lt || gt;
    case ComparisonOperator::GE: return !lt;
    case ComparisonOperator::GT: return gt;
  }
  return false;
}

/// Recognise a point observation @c "Y = c": a @c gate_cmp with the @c EQ
/// operator, one wire a bare @c gate_rv leaf @p leaf_out, the other a
/// constant @c gate_value @p datum_out.  This is the internal form of
/// @c observe(Y, c) -- the conditioning-evidence interpretation of the
/// equality, a likelihood weight by the leaf's density/mass at @c c (a
/// continuous point event is measure-zero as a rejection interval, so this
/// is the only meaningful reading of it as evidence).  Returns @c false for
/// an inequality, a non-leaf scalar, or a non-constant right side (those
/// stay ordinary Boolean events).
bool matchPointObservationCmp(const GenericCircuit &gc, gate_t g,
                              gate_t &leaf_out, double &datum_out)
{
  if(gc.getGateType(g) != gate_cmp) return false;
  const auto &wires = gc.getWires(g);
  if(wires.size() != 2) return false;
  bool ok = false;
  ComparisonOperator op = cmpOpFromOid(gc.getInfos(g).first, ok);
  if(!ok || op != ComparisonOperator::EQ) return false;
  auto try_side = [&](gate_t rv_side, gate_t const_side) {
    if(gc.getGateType(rv_side) != gate_rv) return false;
    if(gc.getGateType(const_side) != gate_value) return false;
    try { datum_out = parseDoubleStrict(gc.getExtra(const_side)); }
    catch(const CircuitException &) { return false; }
    leaf_out = rv_side;
    return true;
  };
  return try_side(wires[0], wires[1]) || try_side(wires[1], wires[0]);
}

/// Per-iteration sampler state shared between the Boolean and scalar
/// recursions.
class Sampler {
public:
  Sampler(const GenericCircuit &gc, std::mt19937_64 &rng)
    : gc_(gc), rng_(rng), bool_stamp_(gc.getNbGates(), 0),
      bool_value_(gc.getNbGates(), 0) {}

  /// Reset per-iteration memo caches.
  void resetIteration() {
    scalar_cache_.clear();
    // The Boolean memo and the equation systems' solutions are stamped with
    // the iteration: a new one invalidates them all, without clearing or
    // reallocating per world.  On the (rare) wrap of the counter, reset the
    // stamps.
    if(++iteration_ == 0) {
      std::fill(bool_stamp_.begin(), bool_stamp_.end(), 0);
      for(auto &kv : fix_state_) {
        std::fill(kv.second.reached.begin(), kv.second.reached.end(), 0);
        kv.second.solved = 0;
      }
      iteration_ = 1;
    }
  }

  bool evalBool(gate_t g);
  /// The value of @p g in this world; empty where it has none (an
  /// aggregate over no row, a NULL, a division by zero) -- a NaN is a
  /// value, the one a float can hold.
  std::optional<double> evalScalar(gate_t g);
  double evalWeight(gate_t g);

  /// Read the inputs from @p world instead of drawing them (enumeration
  /// of the possible worlds); @c nullptr draws them again.
  void fixInputs(const std::unordered_map<gate_t, bool> *world) {
    fixed_ = world;
  }

  /// Number of gates read so far, in all worlds.
  unsigned long visits() const { return visits_; }

private:
  /// Build the per-draw Distribution for a (possibly latent) gate_rv leaf,
  /// resolving wired parameters through evalScalar (so a shared latent
  /// lands in scalar_cache_ and couples the callers), with the
  /// parameter-domain guard.  Outputs the resolved parameters in p1/p2.
  std::unique_ptr<Distribution> buildRvDistribution(
    gate_t leaf, const DistributionTemplate &tmpl, double &p1, double &p2);

  const GenericCircuit &gc_;
  std::mt19937_64 &rng_;
  unsigned long visits_ = 0;
  // Truth of each gate in this world, indexed by gate: valid where its stamp
  // is the current iteration (see resetIteration), so that a world costs no
  // hash-node allocation per gate.
  unsigned iteration_ = 1;
  std::vector<unsigned> bool_stamp_;
  std::vector<char> bool_value_;
  const char *boolMemo(gate_t g) const {
    const auto i = static_cast<std::size_t>(g);
    return i < bool_stamp_.size() && bool_stamp_[i] == iteration_
           ? &bool_value_[i] : nullptr;
  }
  void setBoolMemo(gate_t g, bool v) {
    const auto i = static_cast<std::size_t>(g);
    if(i >= bool_stamp_.size()) {
      bool_stamp_.resize(i + 1, 0);
      bool_value_.resize(i + 1, 0);
    }
    bool_stamp_[i] = iteration_;
    bool_value_[i] = v;
  }
  std::unordered_map<gate_t, std::optional<double>> scalar_cache_;
  const std::unordered_map<gate_t, bool> *fixed_ = nullptr;
  // Per-gate_rv Distribution, constructed once and reused across iterations
  // (NOT cleared in resetIteration): sampling then never re-parses the spec
  // or re-constructs the Distribution per draw.
  std::unordered_map<gate_t, std::unique_ptr<Distribution>> dist_cache_;

  /// An equation system met: its linear forms, read once, and the part of
  /// its least solution explored in the current world, shared by all the
  /// rows of the system (unknown @c i is known to hold where
  /// <tt>reached[i] == solved</tt>, the iteration it was explored in; the
  /// exploration resumes from @c queue at @c next).  Kept across
  /// iterations, buffers included.
  struct FixState {
    FixSystemLinear lin;
    std::vector<std::size_t> seeds; ///< Unknowns with a constant part
    std::vector<unsigned> reached;
    std::vector<std::size_t> queue;
    std::size_t next = 0;
    unsigned solved = 0;
  };
  /// Whether unknown @p i of @p sys holds in this world: the least solution
  /// is explored from the seeds only until it reaches @p i (or is complete).
  bool fixUnknownHolds(gate_t sys, std::size_t i);
  /// Whether every gate of @p conj is true in this world.
  bool conjunctionHolds(const std::vector<gate_t> &conj);

  /// The multivalued blocks of the circuit: the alternatives
  /// (@c gate_mulinput) of each key.  Read at the first alternative met,
  /// kept across iterations.
  struct Block {
    /// The gates of the block, each with the index of its outcome.
    std::vector<std::pair<gate_t, unsigned> > alternatives;
    /// The distinct outcomes, each with the cumulative probability up to it.
    std::vector<std::pair<double, unsigned> > outcomes;
  };
  std::unordered_map<gate_t, Block> blocks_;
  bool blocks_read_ = false;
  const Block &blockOf(gate_t key);
  /// Draw the block of alternative @p g in this world: at most one of its
  /// alternatives is true, none with the probability they leave.  Memoises
  /// the truth value of them all.
  void drawBlock(gate_t g);
  /// Memoise that the block of @p key takes the outcome of index @p value
  /// (none if empty) in this world.  The copies of an alternative made for a
  /// scaled or shifted variable have the same key and index, and are the same
  /// event.
  void setBlock(gate_t key, std::optional<unsigned> value);
  std::unordered_map<gate_t, FixState> fix_state_;
};

bool Sampler::conjunctionHolds(const std::vector<gate_t> &conj)
{
  for(gate_t g : conj)
    if(!evalBool(g))
      return false;
  return true;
}

const Sampler::Block &Sampler::blockOf(gate_t key)
{
  if(!blocks_read_) {
    for(std::size_t i = 0; i < gc_.getNbGates(); ++i) {
      const gate_t m{static_cast<std::underlying_type<gate_t>::type>(i)};
      if(gc_.getGateType(m) == gate_mulinput && !gc_.getWires(m).empty())
        blocks_[gc_.getWires(m)[0]].alternatives.emplace_back(
          m, gc_.getInfos(m).first);
    }
    for(auto &[k, block] : blocks_) {
      std::unordered_set<unsigned> seen;
      double cum = 0.;
      for(const auto &[m, value] : block.alternatives)
        if(seen.insert(value).second) {
          cum += gc_.getProb(m);
          block.outcomes.emplace_back(cum, value);
        }
    }
    blocks_read_ = true;
  }
  return blocks_.at(key);
}

void Sampler::setBlock(gate_t key, std::optional<unsigned> value)
{
  for(const auto &[m, v] : blockOf(key).alternatives)
    setBoolMemo(m, value && v == *value);
}

void Sampler::drawBlock(gate_t g)
{
  if(gc_.getWires(g).empty())
    throw CircuitException("gate_mulinput must have a key");
  const gate_t key = gc_.getWires(g)[0];

  std::uniform_real_distribution<double> u(0.0, 1.0);
  const double r = u(rng_);
  std::optional<unsigned> value;
  const auto &outcomes = blockOf(key).outcomes;
  const auto it = std::upper_bound(
    outcomes.begin(), outcomes.end(), r,
    [](double x, const auto &o) { return x < o.first; });
  if(it != outcomes.end())
    value = it->second;
  setBlock(key, value);
}

bool Sampler::fixUnknownHolds(gate_t sys, std::size_t target)
{
  auto it = fix_state_.find(sys);
  if(it == fix_state_.end()) {
    FixState st;
    st.lin = gc_.linearizeFixSystem(sys);
    for(std::size_t i = 0; i < st.lin.n; ++i)
      if(!st.lin.b[i].empty())
        st.seeds.push_back(i);
    st.reached.assign(st.lin.n, 0);
    it = fix_state_.emplace(sys, std::move(st)).first;
  }
  FixState &st = it->second;
  const FixSystemLinear &l = st.lin;
  if(target >= l.n)
    throw CircuitException("gate_fixpoint index out of range");

  /* x_i = b_i | OR_j (a_ij & x_j) in a Boolean world: the least solution is
   * the set of unknowns reachable from those whose constant part holds,
   * along the terms whose coefficient holds.  It is explored breadth-first,
   * only as far as the unknown asked for, and resumed for another one of the
   * same world.  A coefficient is only evaluated when its unknown is
   * reached, so the inputs it reads are drawn lazily, consistently with the
   * rest of the world through the memo. */
  const unsigned now = iteration_;
  auto &reached = st.reached;
  auto &queue = st.queue;
  if(st.solved != now) {
    st.solved = now;
    queue.clear();
    st.next = 0;
    for(const std::size_t i : st.seeds)
      for(const auto &conj : l.b[i])
        if(conjunctionHolds(conj)) {
          reached[i] = now;
          queue.push_back(i);
          break;
        }
  }
  while(reached[target] != now && st.next < queue.size()) {
    if((st.next & 4095) == 0)
      provsql_poll_interrupt();
    const std::size_t j = queue[st.next++];
    for(const auto &[i, conj] : l.out[j])
      if(reached[i] != now && conjunctionHolds(conj)) {
        reached[i] = now;
        queue.push_back(i);
      }
  }
  return reached[target] == now;
}

bool Sampler::evalBool(gate_t g)
{
  ++visits_;
  if(const char *m = boolMemo(g)) return *m;

  bool result = false;
  const auto type = gc_.getGateType(g);
  const auto &wires = gc_.getWires(g);

  switch(type) {
    case gate_input:
    case gate_update:
    {
      if(fixed_ != nullptr) {
        result = fixed_->at(g);
        break;
      }
      std::uniform_real_distribution<double> u(0.0, 1.0);
      result = u(rng_) < gc_.getProb(g);
      break;
    }
    case gate_plus:
      result = false;
      for(gate_t c : wires) {
        if(evalBool(c)) { result = true; break; }
      }
      break;
    case gate_times:
      result = true;
      for(gate_t c : wires) {
        if(!evalBool(c)) { result = false; break; }
      }
      break;
    case gate_monus:
      if(wires.size() != 2)
        throw CircuitException("gate_monus must have exactly two children");
      result = evalBool(wires[0]) && !evalBool(wires[1]);
      break;
    case gate_zero:
      result = false;
      break;
    case gate_one:
      result = true;
      break;
    case gate_cmp:
    {
      if(wires.size() != 2)
        throw CircuitException("gate_cmp must have exactly two children");
      bool ok;
      ComparisonOperator op = cmpOpFromOid(gc_.getInfos(g).first, ok);
      if(!ok)
        throw CircuitException(
                "gate_cmp: unsupported operator OID " +
                std::to_string(gc_.getInfos(g).first));
      result = applyCmp(evalScalar(wires[0]), op, evalScalar(wires[1]));
      break;
    }
    case gate_mulinput:
      drawBlock(g);
      return *boolMemo(g);
    case gate_delta:
      // δ-semiring operator: identity on the Boolean semiring, so the
      // sampled truth value is just the wrapped child's.  Showed up
      // when conditioning on a row's provenance() in an aggregate
      // query (HAVING / GROUP BY paths can splice δ over the
      // semimod's k-side).
      if(wires.size() != 1)
        throw CircuitException("gate_delta must have exactly one child");
      result = evalBool(wires[0]);
      break;
    case gate_assumed:
      // Structural Boolean-rewrite marker: identity on the Boolean
      // semiring, so the sampled truth value is the wrapped child's.
      // The marker exists to refuse non-Boolean-compat evaluation; MC
      // sampling for probability is always Boolean-compat.
      if(wires.size() != 1)
        throw CircuitException(
                "gate_assumed must have exactly one child");
      result = evalBool(wires[0]);
      break;
    case gate_annotation:
      // Transparent annotation wrapper (inversion-free certificate / order
      // key): identity, so the sampled truth value is the wrapped child's.
      if(wires.size() != 1)
        throw CircuitException("gate_annotation must have exactly one child");
      result = evalBool(wires[0]);
      break;
    case gate_project:
    case gate_eq:
      // Where-provenance wrappers: identity on the Boolean semiring.
      if(wires.empty())
        throw CircuitException("a projection or equality gate needs a child");
      result = evalBool(wires[0]);
      break;
    case gate_fixpoint:
    {
      // A row of a recursion on cyclic data: one unknown of the least
      // solution of its equation system, solved in this world.
      if(wires.size() != 1 || gc_.getGateType(wires[0]) != gate_fixsystem)
        throw CircuitException(
                "gate_fixpoint must have exactly one child, a gate_fixsystem");
      const unsigned idx = gc_.getInfos(g).first;
      if(idx < 1)
        throw CircuitException("gate_fixpoint index out of range");
      result = fixUnknownHolds(wires[0], idx - 1);
      break;
    }
    default:
      throw CircuitException(
              "Unsupported gate type in Boolean evaluation: " +
              std::string(gate_type_name[type]));
  }

  setBoolMemo(g, result);
  return result;
}

std::optional<double> Sampler::evalScalar(gate_t g)
{
  ++visits_;
  auto it = scalar_cache_.find(g);
  if(it != scalar_cache_.end()) return it->second;

  std::optional<double> result = 0.0;
  const auto type = gc_.getGateType(g);
  const auto &wires = gc_.getWires(g);

  switch(type) {
    case gate_value:
      /* The NULL value (a NULL branch of a CASE): undefined, as an aggregate
       * over no row */
      if(gc_.getUUID(g) == PROVSQL_GATE_NULL_UUID)
        result = std::nullopt;
      else
        result = parseDoubleStrict(gc_.getExtra(g));
      break;
    case gate_rv:
    {
      // Fast path: an all-literal leaf builds its Distribution once and
      // reuses it across iterations (dist_cache_ is never reset), so
      // sampling never re-parses the spec.  A latent (parametric) leaf,
      // whose parameters are wire references resolved per iteration,
      // bypasses that cache: its distribution changes every draw.
      auto dit = dist_cache_.find(g);
      if(dit != dist_cache_.end()) {
        result = dit->second->sample(rng_);
        break;
      }
      auto tmpl = parse_distribution_template(gc_.getExtra(g));
      if(!tmpl)
        throw CircuitException(
                "Malformed gate_rv extra: " + gc_.getExtra(g));
      if(!tmpl->parametric()) {
        DistributionSpec spec{tmpl->family, tmpl->p1.literal, tmpl->p2.literal};
        dit = dist_cache_.emplace(g, makeDistribution(spec)).first;
        result = dit->second->sample(rng_);
        break;
      }
      // Parametric leaf: resolve each wired parameter from the gate's
      // wires via evalScalar (so a latent shared across leaves lands in
      // scalar_cache_ and couples them), then build the family instance
      // for this draw's parameters.  The (double,double) factory and the
      // Distribution interface are untouched -- only the parameters'
      // source changes.
      double p1, p2;
      result = buildRvDistribution(g, *tmpl, p1, p2)->sample(rng_);
      break;
    }
    case gate_arith:
    {
      if(wires.empty())
        throw CircuitException("gate_arith must have at least one child");
      auto op = static_cast<provsql_arith_op>(gc_.getInfos(g).first);
      // Arithmetic is strict: an operand with no value in this world leaves
      // the result without one.  PERCENTILE reads its wires itself (a row
      // with no value is skipped there, as SQL skips a NULL).
      std::vector<double> v;
      if(op != PROVSQL_ARITH_PERCENTILE) {
        v.reserve(wires.size());
        bool undefined = false;
        for(gate_t c : wires) {
          auto x = evalScalar(c);
          if(!x) { undefined = true; break; }
          v.push_back(*x);
        }
        if(undefined) {
          result = std::nullopt;
          break;
        }
      }
      switch(op) {
        case PROVSQL_ARITH_PLUS:
        {
          double r = 0.0;
          for(double x : v) r += x;
          result = r;
          break;
        }
        case PROVSQL_ARITH_TIMES:
        {
          double r = 1.0;
          for(double x : v) r *= x;
          result = r;
          break;
        }
        case PROVSQL_ARITH_MINUS:
          if(wires.size() != 2)
            throw CircuitException("gate_arith MINUS must be binary");
          result = v[0] - v[1];
          break;
        case PROVSQL_ARITH_DIV:
        case PROVSQL_ARITH_INTDIV:
        {
          if(wires.size() != 2)
            throw CircuitException(
                    std::string("gate_arith ")
                    + (op == PROVSQL_ARITH_DIV ? "DIV" : "INTDIV")
                    + " must be binary");
          const double num = v[0];
          const double den = v[1];
          // A divisor that is zero in THIS world leaves the world without a
          // value, as SQL leaves the query without a result there: the draw is
          // a missing observation and the moment is taken over the worlds that
          // do have one, exactly as for an aggregate with no contributing row.
          // Dividing anyway gave an infinity that swallowed the estimate --
          // expected(sum(a)/sum(b)) came back Infinity for data whose divisor
          // cancels in one world only, where the same division under a HAVING
          // answers over the other worlds (having_semantics declines this one).
          // The moment estimators skip a world with no value.
          if(den == 0.0)
            result = std::nullopt;
          else if(op == PROVSQL_ARITH_INTDIV)
            result = std::trunc(num / den);
          else
            result = num / den;
          break;
        }
        case PROVSQL_ARITH_NEG:
          if(wires.size() != 1)
            throw CircuitException("gate_arith NEG must be unary");
          result = -v[0];
          break;
        case PROVSQL_ARITH_MAX:
          // n-ary order statistic: max over the sampled children.  Shared
          // base RVs stay coupled through scalar_cache_, so max(x, y) with x,y
          // over the same leaf draws them jointly (correct correlation).
          // In PostgreSQL's order of floats, where NaN is the greatest.
        {
          double r = v[0];
          for(std::size_t i = 1; i < v.size(); ++i)
            if(sql_less(r, v[i])) r = v[i];
          result = r;
          break;
        }
        case PROVSQL_ARITH_MIN:
        {
          double r = v[0];
          for(std::size_t i = 1; i < v.size(); ++i)
            if(sql_less(v[i], r)) r = v[i];
          result = r;
          break;
        }
        case PROVSQL_ARITH_POW:
        {
          if(wires.size() != 2)
            throw CircuitException("gate_arith POW must be binary");
          const double base = v[0];
          const double expo = v[1];
          result = std::pow(base, expo);
          // std::pow is real-valued except for a negative base with a
          // non-integer exponent.  A NaN there is a domain violation,
          // not an undefined world: raise with the fix rather than let
          // the moment estimators silently drop the draw as a missing
          // observation (which would report a biased, implicitly
          // conditioned answer).  A NaN operand (a NaN in the data) gives
          // NaN, as in SQL.
          if(std::isnan(*result) && !std::isnan(base) && !std::isnan(expo))
            throw CircuitException(
                    "pow: negative base drawn with a non-integer exponent ("
                    + std::to_string(base) + " ^ " + std::to_string(expo)
                    + "); restrict the base to be non-negative, e.g. "
                    "pow(greatest(x, 0), p)");
          break;
        }
        case PROVSQL_ARITH_LN:
        {
          if(wires.size() != 1)
            throw CircuitException("gate_arith LN must be unary");
          const double x = v[0];
          // Same rationale as POW: a negative draw is a domain
          // violation, raised rather than silently conditioned away.
          // x = 0 legitimately yields -Infinity (a boundary value of
          // probability zero for continuous arguments).
          if(x < 0.0)
            throw CircuitException(
                    "ln: negative draw (" + std::to_string(x)
                    + "); ln is only defined on [0, +Infinity) -- "
                    "restrict the argument's support");
          result = std::log(x);
          break;
        }
        case PROVSQL_ARITH_EXP:
          if(wires.size() != 1)
            throw CircuitException("gate_arith EXP must be unary");
          result = std::exp(v[0]);
          break;
        case PROVSQL_ARITH_ROUND:
        {
          // SQL round(v) / round(v, d): half away from zero, as numeric
          // rounding is, and to d digits where a second wire gives d.  The
          // value is read per world, so the rounding applies to the value the
          // world has, never to an expectation (rounding does not commute
          // with it, which is why the moment evaluators sample it).
          if(wires.empty() || wires.size() > 2)
            throw CircuitException("gate_arith ROUND takes one or two wires");
          const double x = v[0];
          if(wires.size() == 1) {
            result = std::round(x);
          } else {
            const double d = v[1];
            if(std::isnan(x) || std::isnan(d)) { result = x + d; break; }
            const double f = std::pow(10.0, d);
            result = std::round(x * f) / f;
          }
          break;
        }
        case PROVSQL_ARITH_FLOOR:
          if(wires.size() != 1)
            throw CircuitException("gate_arith FLOOR must be unary");
          result = std::floor(v[0]);
          break;
        case PROVSQL_ARITH_CEIL:
          if(wires.size() != 1)
            throw CircuitException("gate_arith CEIL must be unary");
          result = std::ceil(v[0]);
          break;
        case PROVSQL_ARITH_ABS:
          if(wires.size() != 1)
            throw CircuitException("gate_arith ABS must be unary");
          result = std::fabs(v[0]);
          break;
        case PROVSQL_ARITH_ASFLOAT8:
          if(wires.size() != 1)
            throw CircuitException("gate_arith ASFLOAT8 must be unary");
          result = v[0];   /* already a double */
          break;
        case PROVSQL_ARITH_ASFLOAT4:
          if(wires.size() != 1)
            throw CircuitException("gate_arith ASFLOAT4 must be unary");
          result = static_cast<double>(static_cast<float>(v[0]));
          break;
        case PROVSQL_ARITH_PERCENTILE:
        {
          // Continuous percentile (SQL percentile_cont) over the group's
          // rows: wires are interleaved [ind_1, x_1, ..., ind_n, x_n],
          // the fraction is text-encoded in extra.  Per draw, the values
          // whose 0/1 presence indicator draws 1 are sorted and linearly
          // interpolated at the fraction, NULL values skipped and NaN
          // sorted last as SQL does; a draw with no present value has no
          // value (skipped by the moment estimators like an empty-group
          // avg).
          if(wires.size() < 2 || wires.size() % 2 != 0)
            throw CircuitException(
                    "gate_arith PERCENTILE must have interleaved "
                    "indicator/value wires");
          double fraction;
          try {
            fraction = std::stod(gc_.getExtra(g));
          } catch(const std::exception &) {
            throw CircuitException(
                    "Malformed gate_arith PERCENTILE extra (expected the "
                    "fraction): " + gc_.getExtra(g));
          }
          std::vector<double> members;
          for(std::size_t i = 0; i < wires.size(); i += 2) {
            const auto present = evalScalar(wires[i]);
            if(present && *present >= 0.5) {
              const auto x = evalScalar(wires[i + 1]);
              if(x)
                members.push_back(*x);
            }
          }
          if(members.empty()) {
            result = std::nullopt;
            break;
          }
          std::sort(members.begin(), members.end(), sql_less<double>);
          const double pos = fraction * (members.size() - 1);
          const std::size_t lo = static_cast<std::size_t>(pos);
          const double frac = pos - static_cast<double>(lo);
          result = (lo + 1 < members.size())
            ? members[lo] + frac * (members[lo + 1] - members[lo])
            : members[lo];
          break;
        }
        default:
          throw CircuitException(
                  "Unknown gate_arith operator tag: " +
                  std::to_string(static_cast<unsigned>(op)));
      }
      break;
    }
    case gate_agg:
    {
      // HAVING-style aggregate evaluated per MC iteration: walk the
      // gate_semimod children, keep the rows whose k_gate fires in
      // this world, push their value into a reusable Aggregator,
      // return the finalised scalar.  Closes the priority-4-era gap
      // that made `WHERE rv > 0 GROUP BY x HAVING count(*) > 1`
      // structural-only (see continuous_selection.sql section G).
      //
      // Type plan: we evaluate every numeric path in float8 to stay
      // inside evalScalar's return type.  COUNT is normalised by
      // makeAggregator to SumAgg<long>, so each kept row contributes its
      // value gate cast to long: that gate is 1 for an ordinary row and 0
      // for a NULL one (count(x) does not count NULLs), so the sum of the
      // kept values is exactly count(*) / count(x) -- faithful with no
      // nullability check.  SUM / AVG / MIN / MAX consume the value via
      // evalScalar directly.  Empty groups finalise to NONE; what that
      // means depends on the aggregate and on whether the aggregation is
      // scalar or grouped -- see the NONE arm below.
      AggregationOperator op =
        getAggregationOperator(gc_.getInfos(g).first);
      std::unique_ptr<Aggregator> agg =
        (op == AggregationOperator::COUNT)
          ? makeAggregator(op, ValueType::INT)
          : makeAggregator(op, ValueType::FLOAT);
      if(!agg)
        throw CircuitException(
                "gate_agg: makeAggregator returned null for op " +
                std::to_string(static_cast<int>(op)));
      for(gate_t child : wires) {
        if(gc_.getGateType(child) != gate_semimod) continue;
        const auto &sm = gc_.getWires(child);
        if(sm.size() != 2) continue;
        if(!evalBool(sm[0])) continue;
        // A row whose value is NULL contributes nothing, as in SQL.
        const auto x = evalScalar(sm[1]);
        if(!x) continue;
        if(op == AggregationOperator::COUNT) {
          agg->add(AggValue(static_cast<long>(*x)));
        } else {
          agg->add(AggValue(*x));
        }
      }
      AggValue r = agg->finalize();
      switch(r.getType()) {
        case ValueType::INT:
          result = static_cast<double>(std::get<long>(r.v));
          break;
        case ValueType::FLOAT:
          result = std::get<double>(r.v);
          break;
        case ValueType::NONE:
          // No contributor survived this iteration -- either no row of the
          // group is present in this world, or every contributed value was
          // NULL.  SUM / AVG / MIN / MAX are then SQL NULL: no value, which
          // no enclosing gate_cmp holds on (the truth value of a comparison
          // against NULL) and which the moment averagers in Expectation skip
          // as a missing observation, making those estimators conditional on
          // the worlds where the aggregate is defined.
          //
          // COUNT has no NULL to report -- an empty set genuinely counts 0 --
          // but 0 is the right answer only where a row exists to carry it.
          // A scalar aggregation always yields its single row, empty input
          // included, so 0 it is.  For a grouped aggregation an empty group
          // is no row at all: the possible-world semantics excludes that
          // world (having_semantics.hpp enumerates from world 1, and
          // RangeCheck rewrites a trivially-true count comparison to the
          // group-existence gate rather than to gate_one).  Reporting 0
          // there would let a true-on-zero predicate such as
          // `count(*) <= k` hold in a world that contributes no row,
          // inflating the estimate by the probability that the group is
          // empty; no value keeps the enclosing comparison false, which is
          // how this sampler declines a world.
          if(op == AggregationOperator::COUNT &&
             (gc_.getInfos(g).second & PROVSQL_AGG_SCALAR_FLAG) != 0)
            result = 0.0;
          else
            result = std::nullopt;
          break;
        default:
          throw CircuitException(
                  "gate_agg: unsupported aggregate result ValueType in MC");
      }
      break;
    }
    case gate_semimod:
    {
      // Bare semimod root (the user pinned one of an agg's per-row
      // contributions): interpret as a Bernoulli-weighted scalar
      // value · 1_{k fires}.  When the Boolean k child does not fire
      // in this world, the row contributes nothing -- return 0.0
      // (the additive identity), which matches the per-iteration
      // role semimod plays inside gate_agg above.  This makes
      // semimod a legal scalar root for rv_sample / rv_moment /
      // rv_histogram alongside agg.
      const auto &wires = gc_.getWires(g);
      if(wires.size() != 2)
        throw CircuitException(
                "gate_semimod must have exactly two children "
                "[k_gate, value_gate]");
      result = evalBool(wires[0]) ? evalScalar(wires[1])
                                  : std::optional<double>(0.0);
      break;
    }
    case gate_mixture:
    {
      // Two shapes of gate_mixture share this case:
      //
      //  - Classic 3-wire:  [p_token, x_token, y_token].  Draw the
      //    Bernoulli via evalBool, which handles gate_input by
      //    sampling uniform(0,1) < get_prob and memoises on
      //    the Boolean memo; two mixtures sharing the same p_token
      //    therefore see the same draw, and any unrelated Boolean
      //    parent of p_token stays in sync.
      //
      //  - Categorical N-wire: [key, mul_1, ..., mul_n].  Built
      //    directly by the @c provsql.categorical SQL constructor;
      //    each mul_i carries its probability in set_prob and its
      //    outcome value in extra.
      //    We draw a single uniform[0,1) per block, walk the
      //    cumulative probabilities to pick a mulinput, and stash the
      //    Boolean truth values into the Boolean memo so any downstream
      //    Boolean consumer of the mulinputs (independentEvaluation,
      //    OR/AND parents) sees a consistent sampled outcome.
      if(gc_.isCategoricalMixture(g)) {
        // The block may have been drawn already, by a Boolean consumer of one
        // of the mulinputs (drawBlock).
        if(boolMemo(wires[1]) != nullptr) {
          std::size_t drawn = wires.size() - 1;
          for(std::size_t i = 1; i < wires.size(); ++i)
            if(evalBool(wires[i])) { drawn = i; break; }
          result = parseDoubleStrict(gc_.getExtra(wires[drawn]));
          break;
        }
        std::uniform_real_distribution<double> u(0.0, 1.0);
        const double r = u(rng_);
        double cum = 0.0;
        // Default to the last mulinput in case floating-point cumulative
        // sums leave us shy of 1.0 by a few ULPs.
        std::size_t chosen = wires.size() - 1;
        for(std::size_t i = 1; i < wires.size(); ++i) {
          cum += gc_.getProb(wires[i]);
          if(r < cum) { chosen = i; break; }
        }
        setBlock(wires[0],
                 static_cast<unsigned>(gc_.getInfos(wires[chosen]).first));
        result = parseDoubleStrict(gc_.getExtra(wires[chosen]));
        break;
      }
      if(wires.size() != 3)
        throw CircuitException(
                "gate_mixture must have exactly three children "
                "[p_token, x_token, y_token]");
      result = evalBool(wires[0]) ? evalScalar(wires[1])
                                  : evalScalar(wires[2]);
      break;
    }
    case gate_case:
    {
      // Guarded selection [g_1, v_1, ..., g_k, v_k, default] (2k+1 wires):
      // first-match on the current draw.  Evaluating the guards through
      // evalBool and the values through evalScalar in the same iteration
      // keeps shared base RVs coupled (a value and a guard over the same leaf
      // draw jointly), which is exactly why gate_case beats a mixture-of-
      // conditioned lowering that would resample and lose the correlation.
      const auto &wires = gc_.getWires(g);
      if(wires.empty())
        throw CircuitException(
                "gate_case must have at least one child (the default)");
      const std::size_t k = wires.size() / 2;
      bool matched = false;
      for(std::size_t i = 0; i < k; ++i) {
        if(evalBool(wires[2 * i])) {
          result = evalScalar(wires[2 * i + 1]);
          matched = true;
          break;
        }
      }
      if(!matched)
        result = evalScalar(wires.back());  // the default value
      break;
    }
    default:
      throw CircuitException(
              "Unsupported gate type in scalar evaluation: " +
              std::string(gate_type_name[type]));
  }

  scalar_cache_[g] = result;
  return result;
}

std::unique_ptr<Distribution> Sampler::buildRvDistribution(
  gate_t leaf, const DistributionTemplate &tmpl, double &p1, double &p2)
{
  const auto &w = gc_.getWires(leaf);
  auto resolve = [&](const DistributionParam &p) {
    if(p.wire_slot < 0) return p.literal;
    const auto x = evalScalar(w[p.wire_slot]);
    if(!x)
      throw CircuitException(
              "gate_rv " + std::string(tmpl.family->name)
              + ": a parameter has no value in a drawn world (a NULL, or "
              "an aggregate over no row)");
    return *x;
  };
  p1 = resolve(tmpl.p1);
  p2 = resolve(tmpl.p2);
  auto dist = tmpl.family->factory(p1, p2);
  // Parameter-domain policy: a drawn parameter may fall outside the
  // family's domain (a sampled scale/rate/shape <= 0).  Do NOT silently
  // drop such a draw -- that implicitly truncates the prior and biases
  // every downstream moment (same reasoning as the gate_arith POW / LN
  // guards).  integrationRange() returns false exactly when the parameters
  // are degenerate/out-of-domain, so it is the family-agnostic validity
  // gate; raise a specific, actionable error.
  double dlo, dhi;
  if(!dist->integrationRange(dlo, dhi))
    throw CircuitException(
            "gate_rv " + std::string(tmpl.family->name)
            + ": a parameter drawn outside the family's domain "
            "(e.g. a scale/rate/shape <= 0: got "
            + std::to_string(p1) + ", " + std::to_string(p2)
            + "); put a positive-support prior on it, e.g. "
            "gamma / lognormal");
  return dist;
}

double Sampler::evalWeight(gate_t g)
{
  const auto type = gc_.getGateType(g);
  const auto &wires = gc_.getWires(g);
  switch(type) {
    case gate_times: {
      // Evidence conjunction: the product of the children's weights.
      // Short-circuit on a zero factor (a rejected Boolean event or a
      // datum outside a leaf's support) -- the particle is dead.
      double w = 1.0;
      for(gate_t c : wires) {
        w *= evalWeight(c);
        if(w == 0.0) return 0.0;
      }
      return w;
    }
    case gate_observe: {
      // Continuous-density evidence: the observed leaf's pdf at the datum.
      // Resolving the leaf's (possibly latent) parameters through
      // evalScalar populates scalar_cache_, so a latent shared with the
      // queried root couples the weight and the value.
      if(wires.size() != 1)
        throw CircuitException(
                "gate_observe must have exactly one child (the observed leaf)");
      const gate_t leaf = wires[0];
      if(gc_.getGateType(leaf) != gate_rv)
        throw CircuitException(
                "gate_observe child must be a gate_rv leaf");
      const double d = parseDoubleStrict(gc_.getExtra(g));
      auto tmpl = parse_distribution_template(gc_.getExtra(leaf));
      if(!tmpl)
        throw CircuitException(
                "gate_observe: malformed observed gate_rv extra: "
                + gc_.getExtra(leaf));
      double p1, p2;
      return buildRvDistribution(leaf, *tmpl, p1, p2)->pdf(d);
    }
    case gate_cmp: {
      // A point observation "Y = c" on a bare RV leaf is likelihood
      // evidence (the internal form of observe(Y, c)): weight by the
      // leaf's density / mass at c -- pdf for a continuous leaf, pmf for a
      // discrete one (pdf() returns the pmf).  Any other cmp (inequality,
      // non-leaf, non-constant) is an ordinary Boolean event: 0/1 weight.
      gate_t leaf;
      double datum;
      if(matchPointObservationCmp(gc_, g, leaf, datum)) {
        auto tmpl = parse_distribution_template(gc_.getExtra(leaf));
        if(tmpl) {
          double p1, p2;
          return buildRvDistribution(leaf, *tmpl, p1, p2)->pdf(datum);
        }
      }
      return evalBool(g) ? 1.0 : 0.0;
    }
    default:
      // Any other subtree is a Boolean conditioning event: a 0/1 weight,
      // which is exactly rejection conditioning -- so a purely Boolean
      // evidence tree through evalWeight reproduces
      // monteCarloConditionalScalarSamples.
      return evalBool(g) ? 1.0 : 0.0;
  }
}

}  // namespace

double monteCarloRV(const GenericCircuit &gc, gate_t root, unsigned samples)
{
  std::mt19937_64 rng = seedRng();
  Sampler sampler(gc, rng);

  unsigned success = 0;
  for(unsigned i = 0; i < samples; ++i) {
    sampler.resetIteration();
    if(sampler.evalBool(root))
      ++success;

    if(provsql_interrupted)
      throw CircuitException(
              "Interrupted after " + std::to_string(i + 1) + " samples");
  }
  return success * 1.0 / samples;
}

SamplingPilot samplingPilot(const GenericCircuit &gc, gate_t root,
                            unsigned samples)
{
  SamplingPilot pilot;
  std::mt19937_64 seed = seedRng();
  std::seed_seq stream{static_cast<uint32_t>(seed()),
                       static_cast<uint32_t>(seed()), 0x70696c6fu};
  std::mt19937_64 rng(stream);
  Sampler sampler(gc, rng);
  for(unsigned s = 0; s < samples; ++s) {
    provsql_poll_interrupt();
    sampler.resetIteration();
    if(sampler.evalBool(root))
      ++pilot.successes;
    ++pilot.samples;
  }
  if(pilot.samples > 0)
    pilot.visits = static_cast<double>(sampler.visits()) / pilot.samples;
  return pilot;
}

double monteCarloRVStopping(const GenericCircuit &gc, gate_t root,
                            double eps, double delta,
                            unsigned long max_samples,
                            unsigned long &samples_used,
                            bool &reached_target)
{
  samples_used = 0;
  reached_target = false;
  if(max_samples == 0)
    return 0.;

  // DKLR stopping threshold on the success count -- the S=1 Bernoulli case of
  // BooleanCircuit::karpLubyStopping: draw whole-circuit worlds until the
  // success count reaches Y1 and return Y1/N, a relative (eps,delta) estimate
  // of Pr[root]; N adapts to the true Pr[root] (expected Y1/Pr[root]).
  const double e  = std::exp(1.0);
  const double Y  = 4.0 * (e - 2.0) * std::log(2.0 / delta) / (eps * eps);
  const double Y1 = 1.0 + (1.0 + eps) * Y;

  std::mt19937_64 rng = seedRng();
  Sampler sampler(gc, rng);

  unsigned long success = 0;
  for(unsigned long s = 0; s < max_samples; ++s) {
    sampler.resetIteration();
    if(sampler.evalBool(root)) {
      ++success;
      if(static_cast<double>(success) >= Y1) {
        samples_used = s + 1;
        reached_target = true;
        return Y1 / static_cast<double>(samples_used);
      }
    }
    if(provsql_interrupted)
      throw CircuitException(
              "Interrupted after " + std::to_string(s + 1) + " samples");
  }

  // Cap reached before the threshold: the relative target is not met, so return
  // the plain unbiased mean over the spent budget.
  samples_used = max_samples;
  return static_cast<double>(success) / static_cast<double>(max_samples);
}

std::vector<double> monteCarloJointDistribution(
  const GenericCircuit &gc,
  const std::vector<gate_t> &cmps,
  unsigned samples)
{
  const unsigned k = cmps.size();
  if (k == 0)
    throw CircuitException(
      "monteCarloJointDistribution: empty cmps list");
  if (k > 30)
    throw CircuitException(
      "monteCarloJointDistribution: too many cmps in island ("
      + std::to_string(k) + " > 30)");

  std::mt19937_64 rng = seedRng();
  Sampler sampler(gc, rng);

  const std::size_t nb_outcomes = std::size_t{1} << k;
  std::vector<unsigned> counts(nb_outcomes, 0);

  for (unsigned i = 0; i < samples; ++i) {
    sampler.resetIteration();
    std::size_t w = 0;
    for (unsigned j = 0; j < k; ++j) {
      if (sampler.evalBool(cmps[j])) w |= (std::size_t{1} << j);
    }
    ++counts[w];
    if (provsql_interrupted)
      throw CircuitException(
        "Interrupted after " + std::to_string(i + 1) + " samples");
  }

  std::vector<double> probs(nb_outcomes);
  for (std::size_t w = 0; w < nb_outcomes; ++w)
    probs[w] = counts[w] * 1.0 / samples;
  return probs;
}

std::vector<std::optional<double>> monteCarloScalarSamples(
  const GenericCircuit &gc, gate_t root, unsigned samples)
{
  std::mt19937_64 rng = seedRng();
  Sampler sampler(gc, rng);

  std::vector<std::optional<double>> out;
  out.reserve(samples);
  for(unsigned i = 0; i < samples; ++i) {
    sampler.resetIteration();
    out.push_back(sampler.evalScalar(root));

    if(provsql_interrupted)
      throw CircuitException(
              "Interrupted after " + std::to_string(i + 1) + " samples");
  }
  return out;
}

std::vector<double>
definedDraws(const std::vector<std::optional<double>> &samples)
{
  std::vector<double> out;
  out.reserve(samples.size());
  for(const auto &x : samples)
    if(x) out.push_back(*x);
  return out;
}

/** @brief The Boolean inputs the worlds of @p root (and @p event) range over,
 *  or @c nullopt when another random source, an input without a probability,
 *  or more than @p max_inputs inputs make the enumeration inapplicable. */
static std::optional<std::vector<gate_t>>
enumerableInputs(const GenericCircuit &gc, gate_t root,
                 std::optional<gate_t> event, unsigned max_inputs)
{
  std::vector<gate_t> inputs;
  std::unordered_set<gate_t> seen;
  std::stack<gate_t> todo;
  todo.push(root);
  if(event) todo.push(*event);
  while(!todo.empty()) {
    gate_t g = todo.top();
    todo.pop();
    if(!seen.insert(g).second) continue;
    switch(gc.getGateType(g)) {
      case gate_input:
      case gate_update:
        if(std::isnan(gc.getProb(g))) return std::nullopt;
        inputs.push_back(g);
        break;
      case gate_rv:
      case gate_mixture:
      case gate_observe:
      case gate_mulinput:
        return std::nullopt;
      default:
        break;
    }
    if(inputs.size() > max_inputs) return std::nullopt;
    for(gate_t c : gc.getWires(g)) todo.push(c);
  }
  return inputs;
}

std::optional<double>
enumerateBooleanProbability(const GenericCircuit &gc, gate_t root,
                            unsigned max_inputs)
{
  auto inputs_opt = enumerableInputs(gc, root, std::nullopt, max_inputs);
  if(!inputs_opt) return std::nullopt;
  const std::vector<gate_t> &inputs = *inputs_opt;

  std::mt19937_64 rng;  /* unused: every input is fixed */
  Sampler sampler(gc, rng);
  std::unordered_map<gate_t, bool> world;
  sampler.fixInputs(&world);
  double total = 0.0;
  const std::uint64_t n_worlds = std::uint64_t(1) << inputs.size();
  for(std::uint64_t w = 0; w < n_worlds; ++w) {
    double p = 1.0;
    for(std::size_t i = 0; i < inputs.size(); ++i) {
      const bool present = (w >> i) & 1;
      const double pi = gc.getProb(inputs[i]);
      world[inputs[i]] = present;
      p *= present ? pi : 1.0 - pi;
    }
    if(p == 0.0) continue;
    sampler.resetIteration();
    if(sampler.evalBool(root))
      total += p;

    if(provsql_interrupted)
      throw CircuitException("Interrupted after " + std::to_string(w + 1) +
                             " worlds");
  }
  return total;
}

std::optional<std::vector<std::pair<double, std::optional<double>>>>
enumerateScalarWorlds(const GenericCircuit &gc, gate_t root,
                      std::optional<gate_t> event, unsigned max_inputs)
{
  auto inputs_opt = enumerableInputs(gc, root, event, max_inputs);
  if(!inputs_opt) return std::nullopt;
  const std::vector<gate_t> &inputs = *inputs_opt;

  std::mt19937_64 rng;  /* unused: every input is fixed */
  Sampler sampler(gc, rng);
  std::unordered_map<gate_t, bool> world;
  sampler.fixInputs(&world);
  std::vector<std::pair<double, std::optional<double>>> out;
  const std::uint64_t n_worlds = std::uint64_t(1) << inputs.size();
  for(std::uint64_t w = 0; w < n_worlds; ++w) {
    double p = 1.0;
    for(std::size_t i = 0; i < inputs.size(); ++i) {
      const bool present = (w >> i) & 1;
      const double pi = gc.getProb(inputs[i]);
      world[inputs[i]] = present;
      p *= present ? pi : 1.0 - pi;
    }
    if(p == 0.0) continue;
    sampler.resetIteration();
    if(event && !sampler.evalBool(*event)) continue;
    out.emplace_back(p, sampler.evalScalar(root));

    if(provsql_interrupted)
      throw CircuitException("Interrupted after " + std::to_string(w + 1) +
                             " worlds");
  }
  return out;
}

std::pair<std::vector<std::optional<double>>,
          std::vector<std::optional<double>>>
monteCarloScalarPairSamples(const GenericCircuit &gc, gate_t root_a,
                            gate_t root_b, unsigned samples)
{
  std::mt19937_64 rng = seedRng();
  Sampler sampler(gc, rng);

  std::vector<std::optional<double>> out_a, out_b;
  out_a.reserve(samples);
  out_b.reserve(samples);
  for(unsigned i = 0; i < samples; ++i) {
    sampler.resetIteration();
    /* Both roots are evaluated within the same iteration, so a gate_rv /
     * gate_input leaf reachable from both shares its per-iteration draw:
     * the pair (a_i, b_i) is a draw from the JOINT distribution, which is
     * the whole point (mutual information over the marginals alone would
     * be identically zero). */
    out_a.push_back(sampler.evalScalar(root_a));
    out_b.push_back(sampler.evalScalar(root_b));

    if(provsql_interrupted)
      throw CircuitException(
              "Interrupted after " + std::to_string(i + 1) + " samples");
  }
  return {std::move(out_a), std::move(out_b)};
}

ConditionalScalarSamples monteCarloConditionalScalarSamples(
  const GenericCircuit &gc, gate_t root, gate_t event_root, unsigned samples)
{
  std::mt19937_64 rng = seedRng();
  Sampler sampler(gc, rng);

  ConditionalScalarSamples out;
  out.attempted = 0;
  out.accepted.reserve(samples);

  for(unsigned i = 0; i < samples; ++i) {
    sampler.resetIteration();
    /* Evaluate the indicator FIRST: this populates the Boolean memo AND
     * scalar_cache_ for every gate_rv / gate_input that the event
     * touches, so the subsequent evalScalar(root) reads the same
     * draws.  Shared gate_t leaves between root and event_root are
     * therefore correctly coupled across the indicator and the
     * value. */
    if(sampler.evalBool(event_root)) {
      out.accepted.push_back(sampler.evalScalar(root));
    }
    ++out.attempted;

    if(provsql_interrupted)
      throw CircuitException(
              "Interrupted after " + std::to_string(i + 1) + " samples");
  }
  return out;
}

ConditionalScalarPairSamples monteCarloConditionalScalarPairSamples(
  const GenericCircuit &gc, gate_t root_a, gate_t root_b,
  gate_t event_root, unsigned samples)
{
  std::mt19937_64 rng = seedRng();
  Sampler sampler(gc, rng);

  ConditionalScalarPairSamples out;
  out.attempted = 0;
  out.xs.reserve(samples);
  out.ys.reserve(samples);

  for(unsigned i = 0; i < samples; ++i) {
    sampler.resetIteration();
    /* Indicator first (populating the per-iteration caches), then both
     * values against the same caches: shared leaves couple across the
     * event and the two roots, per monteCarloConditionalScalarSamples. */
    if(sampler.evalBool(event_root)) {
      out.xs.push_back(sampler.evalScalar(root_a));
      out.ys.push_back(sampler.evalScalar(root_b));
    }
    ++out.attempted;

    if(provsql_interrupted)
      throw CircuitException(
              "Interrupted after " + std::to_string(i + 1) + " samples");
  }
  return out;
}

std::optional<std::vector<double>>
try_truncated_closed_form_sample(const GenericCircuit &gc, gate_t root,
                                 gate_t event_root, unsigned n)
{
  auto m = matchTruncatedSingleRv(gc, root, event_root);
  if (!m) return std::nullopt;

  /* Per-family rejection-free scheme (Distribution::sampleTruncated);
   * a family without one (Erlang: needs the inverse regularised
   * incomplete gamma) returns nullopt and the MC-rejection fallback
   * handles it. */
  std::mt19937_64 rng = seedRng();
  return makeDistribution(m->spec)->sampleTruncated(rng, m->lo, m->hi, n);
}

WeightedPosterior importanceSampleConditional(
  const GenericCircuit &gc, gate_t root, gate_t evidence, unsigned samples)
{
  std::mt19937_64 rng = seedRng();
  Sampler sampler(gc, rng);

  WeightedPosterior out;
  out.particles.reserve(samples);

  for(unsigned i = 0; i < samples; ++i) {
    sampler.resetIteration();
    /* Evaluate the evidence FIRST: this fills scalar_cache_ for every
     * latent the evidence touches, so the subsequent evalScalar(root)
     * reads the same latent draw -- coupling the weight and the value. */
    const double w = sampler.evalWeight(evidence);
    ++out.attempted;
    if(w > 0.0) {
      /* A draw where the root has no value is a missing observation: it
       * weighs in the evidence, not in the posterior statistics. */
      const auto x = sampler.evalScalar(root);
      if(x)
        out.particles.push_back({*x, w});
      out.weight_sum += w;
      out.weight_sq_sum += w * w;
    }
    /* A zero-weight draw contributes 0 to every weighted sum but still
     * counts in `attempted`, so evidence() = weight_sum / attempted is the
     * marginal likelihood P(data). */

    if(provsql_interrupted)
      throw CircuitException(
              "Interrupted after " + std::to_string(i + 1) + " samples");
  }
  return out;
}

double importanceEvidence(const GenericCircuit &gc, gate_t evidence,
                          unsigned samples)
{
  if(samples == 0) return 0.0;
  std::mt19937_64 rng = seedRng();
  Sampler sampler(gc, rng);

  double sw = 0.0;
  for(unsigned i = 0; i < samples; ++i) {
    sampler.resetIteration();
    sw += sampler.evalWeight(evidence);
    if(provsql_interrupted)
      throw CircuitException(
              "Interrupted after " + std::to_string(i + 1) + " samples");
  }
  return sw / static_cast<double>(samples);
}

std::vector<double> posteriorResample(const WeightedPosterior &post,
                                      unsigned n)
{
  std::vector<double> out;
  if(post.particles.empty() || post.weight_sum <= 0.0) return out;
  /* Cumulative weights for inverse-CDF resampling. */
  std::vector<double> cum;
  cum.reserve(post.particles.size());
  double c = 0.0;
  for(const auto &pw : post.particles) { c += pw.second; cum.push_back(c); }

  std::mt19937_64 rng = seedRng();
  std::uniform_real_distribution<double> u(0.0, c);
  out.reserve(n);
  for(unsigned i = 0; i < n; ++i) {
    const double r = u(rng);
    auto it = std::lower_bound(cum.begin(), cum.end(), r);
    std::size_t idx = static_cast<std::size_t>(it - cum.begin());
    if(idx >= post.particles.size()) idx = post.particles.size() - 1;
    out.push_back(post.particles[idx].first);
  }
  return out;
}

bool circuitHasObserve(const GenericCircuit &gc, gate_t root)
{
  std::unordered_set<gate_t> seen;
  std::stack<gate_t> stack;
  stack.push(root);
  while(!stack.empty()) {
    gate_t g = stack.top();
    stack.pop();
    if(!seen.insert(g).second) continue;
    // Either an explicit gate_observe, or a point observation "Y = c" on a
    // bare RV leaf (the equality-conditioning form) -- both are density /
    // mass likelihood evidence the importance-sampling path must weight
    // rather than reject.
    gate_t leaf;
    double datum;
    if(gc.getGateType(g) == gate_observe
       || matchPointObservationCmp(gc, g, leaf, datum))
      return true;
    for(gate_t c : gc.getWires(g)) stack.push(c);
  }
  return false;
}

bool circuitHasFixpoint(const GenericCircuit &gc, gate_t root)
{
  /* A circuit with a multivalued input (a block of repair_key) keeps the
   * Boolean expansion. */
  bool fixpoint = false;
  std::unordered_set<gate_t> seen;
  std::stack<gate_t> stack;
  stack.push(root);
  while(!stack.empty()) {
    gate_t g = stack.top();
    stack.pop();
    if(!seen.insert(g).second) continue;
    const auto t = gc.getGateType(g);
    if(t == gate_mulinput)
      return false;
    if(t == gate_fixpoint)
      fixpoint = true;
    for(gate_t c : gc.getWires(g)) stack.push(c);
  }
  return fixpoint;
}

bool circuitHasRV(const GenericCircuit &gc, gate_t root)
{
  std::unordered_set<gate_t> seen;
  std::stack<gate_t> stack;
  stack.push(root);
  while(!stack.empty()) {
    gate_t g = stack.top();
    stack.pop();
    if(!seen.insert(g).second) continue;
    auto type = gc.getGateType(g);
    // A continuous random variable is signalled by a gate_rv leaf or a
    // gate_mixture root.  gate_arith is NOT itself an RV marker: it is also
    // arithmetic over aggregates (resolved by provsql_having's possible-worlds
    // enumeration).  A genuine RV arithmetic gate_arith still reaches its
    // gate_rv leaves through the child walk below, so it is caught.
    if(type == gate_rv || type == gate_mixture)
      return true;
    for(gate_t c : gc.getWires(g)) stack.push(c);
  }
  return false;
}

bool circuitHasUnresolvedSampleableAgg(const GenericCircuit &gc, gate_t root)
{
  // True iff a gate_agg survives the probability pre-passes AND every surviving
  // one is sample-faithful: SUM / AVG / MIN / MAX / COUNT -- all the aggregates
  // the sampler's gate_agg arm reproduces exactly.  That arm pushes each kept
  // contributor's value into the matching Aggregator: the value gate is the
  // row's contribution (the summed term for SUM; the 0/1 indicator for COUNT,
  // 0 for a NULL row so count(x) does not count NULLs; the compared value for
  // AVG / MIN / MAX), so NULL rows are handled and an empty group finalises to
  // the value the exact HAVING evaluator uses (0 for SUM / COUNT, NaN ->
  // comparison false for AVG / MIN / MAX).  An aggregate that bailed the exact
  // evaluators (whose threshold-lineage expansion would otherwise not terminate
  // for a large-magnitude / large-support aggregate) is then estimated by direct
  // world sampling: the apx-safe corner of the HAVING trichotomy (Re & Suciu).
  // gate_arith over such aggregates is covered (its gate_agg leaves are reached
  // by the walk).  The explicit switch rejects any future aggregate operator the
  // sampler does not yet handle.
  std::unordered_set<gate_t> seen;
  std::stack<gate_t> stack;
  stack.push(root);
  bool any = false;
  while(!stack.empty()) {
    gate_t g = stack.top();
    stack.pop();
    if(!seen.insert(g).second) continue;
    if(gc.getGateType(g) == gate_agg) {
      switch(getAggregationOperator(gc.getInfos(g).first)) {
      case AggregationOperator::SUM:
      case AggregationOperator::AVG:
      case AggregationOperator::MIN:
      case AggregationOperator::MAX:
      case AggregationOperator::COUNT:
        any = true;
        break;
      default:                       // an aggregate the sampler lacks: not routed
        return false;
      }
    }
    for(gate_t c : gc.getWires(g)) stack.push(c);
  }
  return any;
}

bool circuitHasNestedAggValue(const GenericCircuit &gc, gate_t root)
{
  // True iff a gate_semimod carries an aggregate-valued M side: the
  // contribution of a row whose value is itself an aggregate result (an avg of
  // a count, a max of a sum, an aggregate of an arithmetic expression over
  // aggregates -- provenance_semimod_nested).  Such a value is one per
  // possible world, not a constant read off a gate_value, so every closed form
  // declines it and the Boolean view of the comparison cannot be built: only
  // an evaluator that reads a value per world (this sampler, or the exact
  // enumeration of the worlds of the inputs) resolves it.
  std::unordered_set<gate_t> seen;
  std::stack<gate_t> stack;
  stack.push(root);
  while(!stack.empty()) {
    gate_t g = stack.top();
    stack.pop();
    if(!seen.insert(g).second) continue;
    if(gc.getGateType(g) == gate_semimod) {
      const auto &w = gc.getWires(g);
      if(w.size() == 2 && gc.getGateType(w[1]) != gate_value)
        return true;
    }
    for(gate_t c : gc.getWires(g)) stack.push(c);
  }
  return false;
}

}  // namespace provsql
