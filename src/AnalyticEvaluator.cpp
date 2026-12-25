/**
 * @file AnalyticEvaluator.cpp
 * @brief Implementation of the closed-form CDF resolution pass.
 *        See @c AnalyticEvaluator.h for the full docstring.
 */
#include "AnalyticEvaluator.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <unordered_map>
#include <vector>

#include "Aggregation.h"        // ComparisonOperator + cmpOpFromOid
#include "RandomVariable.h"     // parse_distribution_spec, parseDoubleStrict
#include "distributions/Distribution.h"       // makeDistribution, comparatorPairLess
extern "C" {
#include "provsql_utils.h"      // gate_type
}

namespace provsql {

/* pdfAt / cdfAt are the free-function entry points for the cold callers
 * (single-RV-vs-constant decide, curve rendering, shape mass).  The
 * per-family closed forms live in the Distribution subclasses; hot
 * quadrature loops construct the Distribution once and call pdf/cdf on it
 * directly rather than going through these per-point. */
double pdfAt(const DistributionSpec &d, double c)
{
  return makeDistribution(d)->pdf(c);
}

double cdfAt(const DistributionSpec &d, double c)
{
  return makeDistribution(d)->cdf(c);
}

namespace {

/* All four ordered comparators reduce to either F(c) or 1 - F(c)
 * (continuous: @c < and @c <= have the same probability, ditto @c >
 * and @c >=).  EQ / NE on continuous RVs are handled universally by
 * RangeCheck (P(X = c) = 0, P(X != c) = 1, sound in every semiring
 * via gate_zero / gate_one); they should never reach this function. */
double cdfDecide(const DistributionSpec &d, ComparisonOperator op, double c)
{
  double cdf_c = cdfAt(d, c);
  if (std::isnan(cdf_c)) return cdf_c;

  switch (op) {
    case ComparisonOperator::LT:
    case ComparisonOperator::LE:
      return cdf_c;
    case ComparisonOperator::GT:
    case ComparisonOperator::GE:
      return 1.0 - cdf_c;
    case ComparisonOperator::EQ:
    case ComparisonOperator::NE:
      /* Should have been handled upstream by RangeCheck; if we still
       * see one here it means RangeCheck did not run (e.g.
       * provsql.simplify_on_load is off).  Fall through to undecided
       * rather than silently make an inconsistent choice. */
      return std::numeric_limits<double>::quiet_NaN();
  }
  return std::numeric_limits<double>::quiet_NaN();
}

/* Mirror @c provsql_having_detail::flip_op without taking the
 * dependency on @c having_semantics from this file.  Used to
 * normalise @c c @c cmp @c X into @c X @c flip(cmp) @c c. */
ComparisonOperator flipCmpOp(ComparisonOperator op)
{
  switch (op) {
    case ComparisonOperator::LT: return ComparisonOperator::GT;
    case ComparisonOperator::LE: return ComparisonOperator::GE;
    case ComparisonOperator::GT: return ComparisonOperator::LT;
    case ComparisonOperator::GE: return ComparisonOperator::LE;
    case ComparisonOperator::EQ: return ComparisonOperator::EQ;
    case ComparisonOperator::NE: return ComparisonOperator::NE;
  }
  return op;
}

/* P(X op Y) for two independent RVs: the ComparatorRuleRegistry closed
 * forms (Normal-Normal difference, Exp-Exp rate ratio, Uniform-Uniform
 * geometric, registered by the family implementations), else the
 * family-agnostic 1-D quadrature -- both behind comparatorPairLess.  NaN if
 * nothing applies (caller falls back to Monte Carlo).  Continuous
 * throughout, so <,<= share a value and >,>= share its complement; EQ/NE
 * are handled upstream by RangeCheck. */
double rvVsRvDecide(const DistributionSpec &X, const DistributionSpec &Y,
                    ComparisonOperator op)
{
  const auto dX = makeDistribution(X);
  const auto dY = makeDistribution(Y);
  double pLess = comparatorPairLess(*dX, *dY);  /* P(X < Y) */

  if (std::isnan(pLess))
    return pLess;
  if (pLess < 0.0) pLess = 0.0;
  if (pLess > 1.0) pLess = 1.0;
  switch (op) {
    case ComparisonOperator::LT:
    case ComparisonOperator::LE:
      return pLess;
    case ComparisonOperator::GT:
    case ComparisonOperator::GE:
      return 1.0 - pLess;  /* P(X > Y) = 1 - P(X < Y), continuous */
    case ComparisonOperator::EQ:
    case ComparisonOperator::NE:
      return std::numeric_limits<double>::quiet_NaN();
  }
  return std::numeric_limits<double>::quiet_NaN();
}

/* Try to parse a @c gate_value's extra as a double.  Returns NaN on
 * any failure (caller treats NaN as "skip this cmp"). */
double bareValue(const GenericCircuit &gc, gate_t g)
{
  if (gc.getGateType(g) != gate_value)
    return std::numeric_limits<double>::quiet_NaN();
  try { return parseDoubleStrict(gc.getExtra(g)); }
  catch (const CircuitException &) {
    return std::numeric_limits<double>::quiet_NaN();
  }
}

/* Try to parse a @c gate_rv's distribution spec.  Returns @c
 * std::nullopt on any failure. */
std::optional<DistributionSpec>
bareRv(const GenericCircuit &gc, gate_t g)
{
  if (gc.getGateType(g) != gate_rv)
    return std::nullopt;
  return parse_distribution_spec(gc.getExtra(g));
}

/** @brief The alternatives of the block of @p key, by value index: for each
 *  index the first @c gate_mulinput of the circuit that has it.  The
 *  simplifier copies the alternatives of a variable it scales or shifts,
 *  under the same key and indexes, and the copies stand for the same events:
 *  comparisons have to refer to a common representative. */
using BlockAlternatives = std::unordered_map<unsigned, gate_t>;

std::unordered_map<gate_t, BlockAlternatives>
blockAlternatives(const GenericCircuit &gc)
{
  std::unordered_map<gate_t, BlockAlternatives> blocks;
  for (std::size_t i = 0; i < gc.getNbGates(); ++i) {
    const auto g = static_cast<gate_t>(i);
    if (gc.getGateType(g) == gate_mulinput && !gc.getWires(g).empty())
      blocks[gc.getWires(g)[0]].emplace(
        static_cast<unsigned>(gc.getInfos(g).first), g);
  }
  return blocks;
}

bool satisfies(double v, ComparisonOperator op, double c)
{
  switch (op) {
    case ComparisonOperator::LT: return v <  c;
    case ComparisonOperator::LE: return v <= c;
    case ComparisonOperator::GT: return v >  c;
    case ComparisonOperator::GE: return v >= c;
    case ComparisonOperator::EQ: return v == c;
    case ComparisonOperator::NE: return v != c;
  }
  return false;
}

/**
 * @brief Try to decide @p cmp_gate via a closed-form CDF.
 *
 * Recognised shapes:
 * - @c X @c cmp @c c (X a bare @c gate_rv, c a bare @c gate_value)
 * - @c c @c cmp @c X (mirror of the above; flip the comparator)
 * - @c X @c cmp @c Y where both @c X and @c Y are bare normal
 *   @c gate_rv leaves with distinct UUIDs (independence test)
 *
 * Returns the analytical probability in [0, 1] when decided,
 * @c NaN otherwise.
 */
double tryAnalyticDecide(const GenericCircuit &gc, gate_t cmp_gate)
{
  bool ok = false;
  ComparisonOperator op = cmpOpFromOid(gc.getInfos(cmp_gate).first, ok);
  if (!ok) return std::numeric_limits<double>::quiet_NaN();

  const auto &wires = gc.getWires(cmp_gate);
  if (wires.size() != 2) return std::numeric_limits<double>::quiet_NaN();
  gate_t lhs = wires[0], rhs = wires[1];

  /* X cmp c */
  if (auto specX = bareRv(gc, lhs)) {
    double c = bareValue(gc, rhs);
    if (!std::isnan(c)) return cdfDecide(*specX, op, c);
  }

  /* c cmp X */
  if (auto specX = bareRv(gc, rhs)) {
    double c = bareValue(gc, lhs);
    if (!std::isnan(c)) return cdfDecide(*specX, flipCmpOp(op), c);
  }

  /* X cmp Y, both bare RVs of the same family with a closed form
   * (Normal-Normal, Exp-Exp, Uniform-Uniform).  The @c X cmp X same-UUID case
   * is handled upstream by RangeCheck's identity shortcut, so by the time we
   * get here distinct UUIDs implies independence (each RV constructor mints a
   * fresh @c gen_random_uuid token). */
  {
    auto specX = bareRv(gc, lhs);
    auto specY = bareRv(gc, rhs);
    if (specX && specY)
      return rvVsRvDecide(*specX, *specY, op);
  }

  return std::numeric_limits<double>::quiet_NaN();
}

}  // namespace

unsigned runCategoricalCmpResolver(GenericCircuit &gc)
{
  unsigned resolved = 0;
  const auto nb = gc.getNbGates();
  std::optional<std::unordered_map<gate_t, BlockAlternatives> > blocks;

  for (std::size_t i = 0; i < nb; ++i) {
    const auto cmp = static_cast<gate_t>(i);
    if (gc.getGateType(cmp) != gate_cmp) continue;
    const auto &wires = gc.getWires(cmp);
    if (wires.size() != 2) continue;
    bool ok = false;
    ComparisonOperator op = cmpOpFromOid(gc.getInfos(cmp).first, ok);
    if (!ok) continue;

    gate_t mix = wires[0];
    double c = bareValue(gc, wires[1]);
    if (!gc.isCategoricalMixture(mix)) {
      mix = wires[1];
      c = bareValue(gc, wires[0]);
      op = flipCmpOp(op);
      if (!gc.isCategoricalMixture(mix)) continue;
    }
    if (std::isnan(c)) continue;

    if (!blocks) blocks = blockAlternatives(gc);
    const auto &mw = gc.getWires(mix);
    const auto &alternatives = blocks->at(mw[0]);
    std::vector<gate_t> matching;
    bool parsed = true;
    for (std::size_t k = 1; k < mw.size(); ++k) {
      double v;
      try { v = parseDoubleStrict(gc.getExtra(mw[k])); }
      catch (const CircuitException &) { parsed = false; break; }
      if (satisfies(v, op, c))
        matching.push_back(alternatives.at(
          static_cast<unsigned>(gc.getInfos(mw[k]).first)));
    }
    if (!parsed) continue;
    gc.resolveToPlus(cmp, std::move(matching));
    ++resolved;
  }
  return resolved;
}

unsigned runAnalyticEvaluator(GenericCircuit &gc)
{
  unsigned resolved = 0;
  const auto nb = gc.getNbGates();

  /* Snapshot the cmp-gate ids so in-place rewrites don't affect the
   * iteration: same pattern as @c runRangeCheck. */
  std::vector<gate_t> cmps;
  for (std::size_t i = 0; i < nb; ++i) {
    auto g = static_cast<gate_t>(i);
    if (gc.getGateType(g) == gate_cmp)
      cmps.push_back(g);
  }

  for (gate_t c : cmps) {
    if (gc.getGateType(c) != gate_cmp) continue;
    double p = tryAnalyticDecide(gc, c);
    if (!std::isnan(p)) {
      /* Clamp to [0, 1] defensively: floating-point CDF roundoff
       * could in principle produce values marginally outside the
       * unit interval (1 - F(c) for c far in the right tail). */
      if (p < 0.0) p = 0.0;
      if (p > 1.0) p = 1.0;
      gc.resolveCmpToBernoulli(c, p);
      ++resolved;
    }
  }

  return resolved;
}

}  // namespace provsql
