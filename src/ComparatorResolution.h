/**
 * @file ComparatorResolution.h
 * @brief The single comparator-resolution pipeline and the single
 *        Boolean-subcircuit probability entry point, shared by the
 *        probability path and the scalar-moment evaluator.
 *
 * Historically the probability path (@c probability_evaluate) and the
 * moment evaluator (@c Expectation.cpp) each had their own, divergent
 * notion of "resolve the RV comparators, then compute the probability of
 * a Boolean function".  This header collapses both into one place.
 */
#ifndef COMPARATOR_RESOLUTION_H
#define COMPARATOR_RESOLUTION_H

#include "GenericCircuit.h"

namespace provsql {

/** @brief What becomes of the correlated comparators that have no closed
 *  form. */
enum class CorrelatedComparators {
  Tabulate, ///< Sampled beforehand, into a table of their joint distribution
  Leave     ///< Left in the circuit, whose evaluation has to sample them
};

/**
 * @brief Run the comparator-resolution pipeline on @p gc, rewriting every
 *        @c gate_cmp (RV comparison, HAVING aggregate comparison) into
 *        Boolean structure so the downstream @c getBooleanCircuit /
 *        BoolExpr translation never meets a raw comparator.
 *
 * The single source of truth for the resolution pipeline.  Two flags carry
 * the (principled) differences between the two callers:
 *
 * @param gc        the circuit whose comparators are resolved in place.
 * @param root      the gate below which comparators are rewritten.
 * @param simplify  run @c runHybridSimplifier, which folds
 *   @c gate_arith-over-@c gate_rv into closed-form distributions.  Sound for
 *   the probability path (the circuit collapses to Boolean, so a folded
 *   value RV is never observed as a value) but it MUST be false for the
 *   scalar-moment path: that path takes moments over the very value
 *   structure the fold rewrites, and a value-structure shared latent
 *   (@c mu_i + d inside @c normal(mu_i+d, s)) would be decoupled into
 *   independent Normals, corrupting the covariance.
 * @param correlated what @c runHybridDecomposer, which groups correlated
 *   comparators, does with those that have no closed form.  @c Tabulate
 *   makes a @c gate_mulinput joint table (capped at @c JOINT_TABLE_K_MAX) of
 *   @c provsql.rv_mc_samples samples, which any method can then evaluate.
 *   @c Leave is for the moment path, and for the methods that sample the
 *   circuit themselves: the accuracy of such a table would bound theirs.
 *
 * Emits the "shortcut by probability-side pre-pass" NOTICE at
 * @c provsql.verbose_level >= 5.
 */
void resolveComparators(GenericCircuit &gc, gate_t root,
                        bool simplify, CorrelatedComparators correlated);

}  // namespace provsql

#endif /* COMPARATOR_RESOLUTION_H */
