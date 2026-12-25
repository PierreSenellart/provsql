/**
 * @file probability_evaluate.cpp
 * @brief SQL function @c provsql.probability_evaluate() – probabilistic circuit evaluation.
 *
 * Implements @c provsql.probability_evaluate(), which computes the
 * probability that a provenance circuit evaluates to @c true under the
 * tuple-independent probabilistic-database model.
 *
 * The @p method argument selects the computation algorithm:
 * - @c "possible-worlds": exact enumeration of all 2^n worlds.
 * - @c "monte-carlo": approximate via random sampling (fast, inexact).
 * - @c "weightmc": approximate using the @c weightmc model counter.
 * - @c "tree-decomposition": exact via tree-decomposition-based d-DNNF.
 * - @c "independent": exact evaluation for read-once circuits and circuits whose
 *   sharing is certified.
 * - @c "inversion-free": exact via the structured-d-DNNF builder over the
 *   query-derived order; errors unless the root carries an inversion-free
 *   certificate.  The default method also tries it (after @c "independent")
 *   when a certificate is present.
 * - Any external compiler name (@c "d4", @c "c2d", @c "minic2d", @c "dsharp").
 *
 * A SIGINT signal sets a process-local flag that causes the evaluation
 * to abort and return @c NULL (used when the user cancels a long-running
 * probability computation).
 */
extern "C" {
#include "postgres.h"
#include "fmgr.h"
#include "catalog/pg_type.h"
#include "miscadmin.h"
#include "storage/latch.h"
#include "utils/uuid.h"
#include "executor/spi.h"
#include "funcapi.h"               // get_call_result_type, BlessTupleDesc
#include "access/htup_details.h"   // heap_form_tuple
#include "provsql_shmem.h"
#include "provsql_utils.h"
#include "utils/guc.h"

PG_FUNCTION_INFO_V1(probability_evaluate);
PG_FUNCTION_INFO_V1(probability_bounds);
}

#include "c_cpp_compatibility.h"
#include <set>
#include <stack>
#include <map>
#include <unordered_map>
#include <limits>
#include <chrono>
#include <vector>
#include <algorithm>
#include <cmath>
#include <optional>
#include <csignal>
#include <string>
#include <sstream>
#include <cctype>

#include "BooleanCircuit.h"
#include "CircuitFromMMap.h"
#include "provsql_interrupt.h"
#include "GenericCircuit.h"
#include "FixSystemGraph.h"
#include "AnalyticEvaluator.h"
#include "CountCmpEvaluator.h"
#include "MinMaxCmpEvaluator.h"
#include "SumCmpEvaluator.h"
#include "AggMarginalEvaluator.h"
#include "HybridEvaluator.h"
#include "RangeCheck.h"
#include "MonteCarloSampler.h"
#include "ProbCache.h"
#include "external_tool.h"
#include "dDNNFTreeDecompositionBuilder.h"
#include "TreeDecomposition.h"
#include "StructuredDNNF.h"
#include "DTree.h"
#include "ProbabilityMethod.h"
#include "ComparatorResolution.h"
#include "having_semantics.hpp"
#include "provsql_mmap.h"
#include "safe_query_cert.h"
#include "provsql_utils_cpp.h"
#include "tool_registry_sync.h"
#include "semiring/BoolExpr.h"
#include "semiring/Semiring.h"
#include "mobius_evaluate.h"

using namespace std;

namespace {

// ---------------------------------------------------------------------------
// Möbius-route probability sweep (safe-UCQ Möbius-inversion route).
//
// The Möbius compiler (mobius_evaluate.cpp) materialises a circuit rooted at a
// gate_mobius signed combination over certified-independent Boolean islands.
// Its probability is a single linear sweep: the Boolean islands evaluate
// read-once (independent OR / AND), and at each gate_mobius the children's
// probabilities are summed with the stored integer coefficients.  gate_mobius
// nodes nest (an inner MobiusStep is a child of an outer separator's
// independent-OR), so one unified recursion walks the whole mixed circuit.
// ---------------------------------------------------------------------------
double mobiusEvalRec(GenericCircuit &gc, gate_t g, std::map<gate_t,double> &memo)
{
  auto it = memo.find(g);
  if(it != memo.end()) return it->second;
  CHECK_FOR_INTERRUPTS();
  double r;
  switch(gc.getGateType(g)) {
  case gate_input:    r = gc.getProb(g); break;
  case gate_one:      r = 1.0; break;
  case gate_zero:     r = 0.0; break;
  case gate_times: {
    r = 1.0;
    for(gate_t c : gc.getWires(g)) r *= mobiusEvalRec(gc, c, memo);
    break;
  }
  case gate_plus: {          // independent OR (read-once by construction)
    double pn = 1.0;
    for(gate_t c : gc.getWires(g)) pn *= (1.0 - mobiusEvalRec(gc, c, memo));
    r = 1.0 - pn;
    break;
  }
  case gate_monus: {         // monus(one, x) = NOT x
    const auto &w = gc.getWires(g);
    if(w.size()!=2)
      throw CircuitException("mobius: malformed monus gate");
    r = mobiusEvalRec(gc, w[0], memo) - mobiusEvalRec(gc, w[1], memo);
    if(r < 0.) r = 0.;
    break;
  }
  case gate_mobius: {        // signed Möbius combination
    const auto &w = gc.getWires(g);
    const std::string extra = gc.getExtra(g);
    // extra is a space-separated list of "uuid:coeff" (coefficients keyed by
    // child UUID, so wire order / dedup do not matter), plus an optional
    // "L:<uuid>" naming the literal-lineage child, which the probability
    // shortcut ignores (it is there only for the non-probability evaluators).
    std::map<std::string,long> co;
    std::string lineage;
    {
      std::size_t i = 0;
      while(i < extra.size()) {
        while(i < extra.size() && (extra[i]==' '||extra[i]=='\t')) ++i;
        if(i >= extra.size()) break;
        std::size_t j = i;
        while(j < extra.size() && extra[j]!=' ' && extra[j]!='\t') ++j;
        const std::string tok = extra.substr(i, j-i);
        if(tok.size()>2 && tok[0]=='L' && tok[1]==':')
          lineage = tok.substr(2);
        else {
          const std::size_t colon = tok.rfind(':');
          if(colon != std::string::npos)
            co[tok.substr(0,colon)] =
              std::strtol(tok.substr(colon+1).c_str(), nullptr, 10);
        }
        i = j;
      }
    }
    double v = 0.;
    for(std::size_t i=0;i<w.size();++i) {
      const std::string u = uuid2string(string2uuid(gc.getUUID(w[i])));
      if(u == lineage)
        continue;                            // the literal lineage: not summed
      auto cit = co.find(u);
      if(cit == co.end())
        throw CircuitException("mobius: a gate_mobius child has no coefficient");
      v += static_cast<double>(cit->second) * mobiusEvalRec(gc, w[i], memo);
    }
    // The true value is a probability; a small fp excursion is folded away,
    // a larger one means a compiler bug -- warn (a free sanity check).
    constexpr double tol = 1e-9;
    if(v < -tol || v > 1.0 + tol)
      provsql_warning("mobius: signed combination left [0,1] before clamping "
                      "(value %g) -- possible compiler bug", v);
    if(v < 0.) v = 0.; else if(v > 1.) v = 1.;
    r = v;
    break;
  }
  default:
    throw CircuitException("mobius: unsupported gate type in the Möbius-route "
                           "circuit");
  }
  memo[g] = r;
  return r;
}

/// The literal-lineage child UUID of a gate_mobius-rooted @p token (the "L:"
/// entry in extra), read from the RAW circuit -- the load-time simplifier may
/// strip the gate_mobius extra, so a simplified read is unreliable.  Empty if
/// the token carries no lineage (a measure-only build).
std::string mobiusLineageOf(pg_uuid_t token)
{
  const bool s1 = provsql_simplify_on_load;
  const bool s2 = provsql_boolean_provenance;
  const bool s3 = provsql_absorptive_provenance;
  provsql_simplify_on_load = false;
  provsql_boolean_provenance = false;
  provsql_absorptive_provenance = false;
  std::string lineage;
  try {
    GenericCircuit gc = getGenericCircuit(token);
    const std::string ex = gc.getExtra(gc.getGate(uuid2string(token)));
    const std::size_t p = ex.find("L:");
    if(p != std::string::npos) {
      const std::size_t e = ex.find(' ', p);
      lineage = ex.substr(p + 2,
                          e == std::string::npos ? std::string::npos : e - p - 2);
    }
  } catch(...) { /* leave empty */ }
  provsql_simplify_on_load = s1;
  provsql_boolean_provenance = s2;
  provsql_absorptive_provenance = s3;
  return lineage;
}

double mobiusProbabilityImpl(pg_uuid_t token)
{
  // Load the circuit RAW: the load-time simplifier (foldSemiringIdentities /
  // foldBooleanIdentities) rewrites the gate_mobius children's gates, which
  // would break the coefficient<->child association.  The Möbius sweep needs
  // the circuit exactly as the compiler built it.
  const bool s1 = provsql_simplify_on_load;
  const bool s2 = provsql_boolean_provenance;
  const bool s3 = provsql_absorptive_provenance;
  provsql_simplify_on_load = false;
  provsql_boolean_provenance = false;
  provsql_absorptive_provenance = false;
  double r;
  try {
    GenericCircuit gc = getGenericCircuit(token);
    gate_t root = gc.getGate(uuid2string(token));
    std::map<gate_t,double> memo;
    r = mobiusEvalRec(gc, root, memo);
  } catch(...) {
    provsql_simplify_on_load = s1;
    provsql_boolean_provenance = s2;
    provsql_absorptive_provenance = s3;
    throw;
  }
  provsql_simplify_on_load = s1;
  provsql_boolean_provenance = s2;
  provsql_absorptive_provenance = s3;
  return r;
}


/// Trim leading/trailing ASCII spaces and tabs.
string trim_arg(const string &s)
{
  size_t a = s.find_first_not_of(" \t");
  if(a == string::npos)
    return string();
  size_t b = s.find_last_not_of(" \t");
  return s.substr(a, b - a + 1);
}

/**
 * @brief Parsed probability-method argument string.
 *
 * @c kv holds the @c key=value pairs (key lower-cased, @c eps folded to
 * @c epsilon); @c positional holds the comma-separated tokens that carry no
 * @c '=' -- the bare-number (@c monte-carlo) and
 * @c 'delta;epsilon' / @c 'tool;args' (@c weightmc / @c wmc) shortcuts.
 */
struct MethodArgs {
  map<string, string> kv;
  vector<string> positional;
  bool has(const string &k) const { return kv.find(k) != kv.end(); }
  string get(const string &k) const {
    auto it = kv.find(k);
    return it == kv.end() ? string() : it->second;
  }
};

/**
 * @brief Tokenise a probability-method argument string.
 *
 * The grammar is shared by every method: a comma-separated list whose
 * @c key=value items populate @c MethodArgs::kv and whose bare items (no
 * @c '=') go verbatim into @c MethodArgs::positional.  None of these
 * shortcuts use a comma, so each survives as a single positional token (a
 * bare integer for @c monte-carlo, @c 'delta;epsilon' for @c weightmc,
 * @c 'tool;args' for @c wmc), letting the canonical @c key=value form and the
 * shorthand form coexist.
 */
MethodArgs parse_method_args(const string &args)
{
  MethodArgs out;
  stringstream ss(args);
  string tok;
  while(getline(ss, tok, ',')) {
    string t = trim_arg(tok);
    if(t.empty())
      continue;
    auto eq = t.find('=');
    if(eq == string::npos) {
      out.positional.push_back(t);
    } else {
      string key = trim_arg(t.substr(0, eq));
      string val = trim_arg(t.substr(eq + 1));
      transform(key.begin(), key.end(), key.begin(),
                [](unsigned char c){ return tolower(c); });
      if(key == "eps")
        key = "epsilon";
      out.kv[key] = val;
    }
  }
  return out;
}

/// Raise if any kv key lies outside @p allowed, naming the method.
void reject_unknown_keys(const MethodArgs &a, const set<string> &allowed,
                         const char *method)
{
  for(const auto &p : a.kv)
    if(allowed.find(p.first) == allowed.end())
      provsql_error("method '%s': unknown argument key '%s'",
                    method, p.first.c_str());
}

/// Parse a non-negative integer that consumes the whole string.
bool parse_ulong_full(const string &v, unsigned long &out)
{
  if(v.empty() || v.find_first_not_of("0123456789") != string::npos)
    return false;
  try {
    size_t pos = 0;
    out = stoul(v, &pos);
    return pos == v.size();
  } catch(const std::exception &) {
    return false;
  }
}

/// Parse a finite double that consumes the whole string.
bool parse_double_full(const string &v, double &out)
{
  if(v.empty())
    return false;
  try {
    size_t pos = 0;
    out = stod(v, &pos);
    return pos == v.size();
  } catch(const std::exception &) {
    return false;
  }
}

/**
 * @brief Validate and read @c epsilon / @c delta from the parsed args.
 *
 * Shared by every approximate method (@c monte-carlo, @c karp-luby,
 * @c weightmc / @c wmc) so the keys, the @c eps alias, and the
 * @c epsilon in (0,1] / @c delta in (0,1) range checks are uniform.  @p eps and
 * @p delta carry the caller's defaults on entry and are overwritten only when
 * the corresponding key is present.
 */
void parse_eps_delta(const MethodArgs &a, const char *method,
                     double &eps, double &delta)
{
  if(a.has("epsilon") && (!parse_double_full(a.get("epsilon"), eps)
                          || eps <= 0. || eps > 1.))
    provsql_error("method '%s': epsilon must be in (0, 1]", method);
  if(a.has("delta") && (!parse_double_full(a.get("delta"), delta)
                        || delta < 0. || delta >= 1.))
    provsql_error("method '%s': delta must be in [0, 1)", method);
}

/**
 * @brief A resolved sampling request: a fixed count, or an @c (eps,delta) target.
 *
 * @c fixed selects @c samples; otherwise the caller turns @c (eps,delta) into a
 * sample count with its own bound (additive for @c monte-carlo, relative for
 * @c karp-luby).
 */
struct SampleSpec {
  bool fixed = false;
  unsigned long samples = 0;
  double eps = 0.1, delta = 0.05;
  bool has_max = false;
  unsigned long max_samples = 0;
};

/**
 * @brief Parse and validate the argument grammar shared by the sampling methods.
 *
 * The grammar is @c samples=N | a bare integer | @c
 * epsilon=E[,delta=D][,max_samples=M].  This routine only resolves *which* path
 * the user asked for and validates the keys / ranges; the @c (eps,delta) -> N
 * conversion is method-specific and applied by the caller.  An empty argument
 * selects the adaptive path with the default @c (eps=0.1, delta=0.05).
 */
SampleSpec parse_sample_spec(const MethodArgs &a, const char *method)
{
  reject_unknown_keys(a, {"samples", "epsilon", "delta", "max_samples"}, method);

  const bool has_samples = a.has("samples") || !a.positional.empty();
  const bool has_adaptive = a.has("epsilon") || a.has("delta");

  if(a.positional.size() > 1)
    provsql_error("method '%s': too many positional arguments", method);
  if(a.has("samples") && !a.positional.empty())
    provsql_error("method '%s': give either samples= or a bare integer, "
                  "not both", method);
  if(has_samples && has_adaptive)
    provsql_error("method '%s': samples is mutually exclusive with "
                  "epsilon/delta", method);
  if(a.has("max_samples") && !has_adaptive)
    provsql_error("method '%s': max_samples applies only to the adaptive "
                  "epsilon/delta path", method);
  if(a.has("delta") && !a.has("epsilon"))
    provsql_error("method '%s': delta requires epsilon", method);

  SampleSpec s;
  if(has_samples) {
    s.fixed = true;
    const string v = a.has("samples") ? a.get("samples") : a.positional[0];
    if(!parse_ulong_full(v, s.samples) || s.samples == 0)
      provsql_error("method '%s': invalid sample count '%s'", method, v.c_str());
    return s;
  }

  parse_eps_delta(a, method, s.eps, s.delta);
  // delta == 0 is a DETERMINISTIC request: valid only on the tolerance paths
  // ('relative'/'additive'), which route it to the d-tree / an exact method.
  // A sampler invoked by name cannot honour it (infinite sample count).
  if(s.delta == 0. && string(method) != "relative"
                   && string(method) != "additive")
    provsql_error("method '%s': delta must be in (0, 1); delta = 0 "
                  "(deterministic) is supported only on the 'relative' / "
                  "'additive' paths, which route to the d-tree or an exact "
                  "method", method);
  if(a.has("max_samples")) {
    s.has_max = true;
    if(!parse_ulong_full(a.get("max_samples"), s.max_samples) || s.max_samples == 0)
      provsql_error("method '%s': invalid max_samples '%s'", method,
                    a.get("max_samples").c_str());
  }
  return s;
}

/// Clamp a real sample count into @c unsigned @c long, honouring @c max_samples.
unsigned long finalize_adaptive(double nd, const SampleSpec &s)
{
  // Clamp only to stay within unsigned long; the count is otherwise honest,
  // and max_samples / query cancel bound the runtime.
  unsigned long n = (nd >= 9e18) ? static_cast<unsigned long>(9e18)
                                 : static_cast<unsigned long>(nd);
  if(n == 0)
    n = 1;
  if(s.has_max && n > s.max_samples)
    n = s.max_samples;
  return n;
}

/// Format a double compactly for the approximation-guarantee notice.
string fmt_num(double x)
{
  char buf[32];
  snprintf(buf, sizeof(buf), "%.6g", x);
  return string(buf);
}

/**
 * @brief Emit the machine-readable approximation-guarantee NOTICE (verbose>=5).
 *
 * An approximate method's estimate carries an @c (eps,delta) error guarantee;
 * we surface it as a structured NOTICE that downstream UIs (Studio floors
 * @c verbose_level at 5 for evaluation) parse and render.  @p kind is
 * @c "additive" (@c |est-p| <= eps) or @c "relative" (@c est within a
 * @c 1±eps factor of @c p), each holding with probability @c >= 1-delta.
 * Optional fields are omitted when not applicable: @p delta @c < 0,
 * @p samples @c == 0, @p clauses @c < 0, @p tool empty.  Gated on
 * @c verbose_level>=5 so plain SQL evaluation (and the regression suite) stay
 * quiet by default.
 */
void emit_guarantee(const char *kind, double eps, double delta,
                    unsigned long samples, long clauses, const char *tool)
{
  if(provsql_verbose < 5)
    return;
  string msg = "approximation-guarantee: kind=" + string(kind)
             + " eps=" + fmt_num(eps);
  if(delta >= 0.)
    msg += " delta=" + fmt_num(delta);
  if(samples > 0)
    msg += " samples=" + std::to_string(samples);
  if(clauses >= 0)
    msg += " clauses=" + std::to_string(clauses);
  if(tool && *tool)
    msg += " tool=" + string(tool);
  provsql_notice("%s", msg.c_str());
}

/// Whether a @c wmc tool is an approximate (multiplicative-guarantee) counter.
bool is_approx_wmc_tool(const string &tool)
{
  return tool == "weightmc" || tool == "approxmc";
}

/// Extract weightmc's epsilon from a @c wmcCount opt string (@c "delta;epsilon").
double eps_from_wmc_opt(const string &opt)
{
  auto semi = opt.find(';');
  if(semi == string::npos)
    return 0.8;   // no epsilon field: wmcCount's own default tolerance
  double e;
  return (parse_double_full(opt.substr(semi + 1), e) && e > 0.) ? e : 0.8;
}

/**
 * @brief Resolve the @c monte-carlo sample count from the parsed args.
 *
 * A fixed @c samples=N (or bare integer), or an *additive* @c (eps,delta)
 * guarantee: the sample mean of the Bernoulli circuit indicator is within
 * @c eps of the true probability with probability at least @c 1-delta after
 * @c N = ceil(ln(2/delta) / (2*eps^2)) samples (Hoeffding's inequality, so the
 * count is independent of the probability being estimated).  This is an
 * *absolute* error bound; @c karp-luby provides the *relative* one needed on
 * rare-event outputs.  Also emits the additive guarantee NOTICE.
 */
unsigned long monte_carlo_samples(const MethodArgs &a)
{
  SampleSpec s = parse_sample_spec(a, "monte-carlo");
  unsigned long n = s.fixed
    ? s.samples
    : finalize_adaptive(ceil(log(2.0 / s.delta) / (2.0 * s.eps * s.eps)), s);
  // For a fixed N, report the additive eps achieved at the conventional
  // delta=0.05; for the adaptive path, report the requested (eps,delta).
  const double eps = s.fixed
    ? sqrt(log(2.0 / 0.05) / (2.0 * static_cast<double>(n))) : s.eps;
  const double delta = s.fixed ? 0.05 : s.delta;
  emit_guarantee("additive", eps, delta, n, -1, nullptr);
  return n;
}

/**
 * @brief Build the @c wmcCount opt string (@c "delta;epsilon") from the args.
 *
 * Canonical form @c epsilon=E[,delta=D], validated through the same
 * @c parse_eps_delta as the sampling methods; the positional @c 'delta;epsilon'
 * is accepted as a documented legacy alias (forwarded verbatim).  @c wmcCount
 * reads only @c epsilon (it drives the @c {pivotAC} approximation tolerance), so
 * @c delta is carried for the legacy two-field order but is presently inert for
 * the tool.
 */
string wmc_opt_from_args(const MethodArgs &a, const char *method)
{
  if(!a.positional.empty()) {
    if(a.has("epsilon") || a.has("delta"))
      provsql_error("method '%s': give either the legacy 'delta;epsilon' or "
                    "epsilon=/delta=, not both", method);
    if(a.positional.size() > 1)
      provsql_error("method '%s': too many positional arguments", method);
    return a.positional[0];
  }
  reject_unknown_keys(a, {"epsilon", "delta"}, method);
  // weightmc's own epsilon default (0.8) applies when epsilon is omitted, so
  // validate but emit only the fields the user gave.
  double eps = 0.8, delta = 0.5;
  parse_eps_delta(a, method, eps, delta);
  return (a.has("delta") ? a.get("delta") : string()) + ";"
       + (a.has("epsilon") ? a.get("epsilon") : string());
}

/**
 * @brief Run Karp-Luby on a DNF-shaped circuit and surface its guarantee.
 *
 * Two paths, selected by the shared argument grammar:
 *
 * - A fixed @c samples=N (or bare integer): the *stratified* fixed-budget
 *   estimator (@c BooleanCircuit::karpLuby).  Reports the relative @c eps that
 *   @c N rounds deliver over @p m clauses at the conventional @c delta=0.05.
 * - An adaptive @c (eps,delta) target (the default @c eps=0.1, @c delta=0.05):
 *   the Dagum-Karp-Luby-Ross self-adjusting *stopping rule*
 *   (@c BooleanCircuit::karpLubyStopping), which samples until the accept
 *   count reaches @c Y1 = 1+(1+eps)*4*(e-2)*ln(2/delta)/eps^2 and reports the
 *   exact @c (eps,delta) over the rounds actually run.  The cap defaults to the
 *   fixed worst-case round count @c ceil(Y1*m) (so the adaptive run never costs
 *   more than ~(1+eps) times the old fixed bound) and is overridden by
 *   @c max_samples; hitting it before the target downgrades the guarantee to
 *   the relative @c eps achieved at the spent budget (with a warning).
 *
 * Unlike @c monte-carlo's additive bound, this controls the *relative* error,
 * which is what stays meaningful on rare-event outputs.
 */
double evaluate_karp_luby(const BooleanCircuit &c,
                          const std::vector<gate_t> &clauses,
                          const std::vector<std::set<gate_t> > &supports,
                          const MethodArgs &a)
{
  const size_t m = clauses.size();
  const double e  = exp(1.0);
  const double mm = (m == 0) ? 1. : static_cast<double>(m);
  SampleSpec s = parse_sample_spec(a, "karp-luby");

  if(s.fixed) {
    double r = c.karpLuby(clauses, supports, s.samples);
    const double eps =
      sqrt(4.0 * (e - 2.0) * mm * log(2.0 / 0.05) / static_cast<double>(s.samples));
    emit_guarantee("relative", eps, 0.05, s.samples, static_cast<long>(m), nullptr);
    return r;
  }

  // Adaptive: the self-adjusting stopping rule, capped at ceil(Y1*m) by default.
  const double Y  = 4.0 * (e - 2.0) * log(2.0 / s.delta) / (s.eps * s.eps);
  const double Y1 = 1.0 + (1.0 + s.eps) * Y;
  const unsigned long cap =
    s.has_max ? s.max_samples : finalize_adaptive(ceil(Y1 * mm), s);
  unsigned long used = 0;
  bool reached = false;
  double r = c.karpLubyStopping(clauses, supports, s.eps, s.delta,
                                cap, used, reached);
  if(reached || used == 0) {
    emit_guarantee("relative", s.eps, s.delta, used, static_cast<long>(m), nullptr);
  } else {
    const double eps =
      sqrt(4.0 * (e - 2.0) * mm * log(2.0 / 0.05) / static_cast<double>(used));
    provsql_warning("method 'karp-luby': the stopping rule reached its "
                    "%lu-sample cap before the (epsilon=%g, delta=%g) target; "
                    "reporting the relative guarantee achieved at the samples "
                    "spent", cap, s.eps, s.delta);
    emit_guarantee("relative", eps, 0.05, used, static_cast<long>(m), nullptr);
  }
  return r;
}

} // anonymous namespace

/// External entry point for the Möbius-route probability sweep (declared in
/// mobius_evaluate.h, used by the stats SRF in mobius_evaluate.cpp).
double mobius_probability_of(pg_uuid_t token)
{
  return mobiusProbabilityImpl(token);
}

/**
 * @brief Collect the inversion-free per-input order keys for the structured
 *        builder.
 *
 * Walks the @c GenericCircuit @p gc for @c K-prefixed annotation gates whose
 * child is a @c gate_input (the per-input order markers attached by the planner
 * on the certified path), parses each key, and maps the wrapped input to its
 * @c BooleanCircuit variable via @p gc_to_bc.  Returns @c true only if every
 * @c BooleanCircuit input reachable from @p bc_root carries a key (the
 * structured builder needs a total order over all variables); a missing marker
 * means the certified markers are absent / incomplete and the caller must not
 * use the structured path.
 */
static bool collect_inversion_free_keys(
  const GenericCircuit &gc, gate_t gc_root,
  const std::unordered_map<gate_t, gate_t> &gc_to_bc,
  const BooleanCircuit &c, gate_t bc_root,
  std::map<gate_t, StructuredDNNFBuilder::InputKey> &out)
{
  std::set<gate_t> seen;
  std::stack<gate_t> st;
  st.push(gc_root);
  while (!st.empty()) {
    gate_t g = st.top(); st.pop();
    if (!seen.insert(g).second) continue;
    if (gc.getGateType(g) == gate_annotation) {
      std::string ex = gc.getExtra(g);   // must outlive the parse (k points into it)
      SafeCertKey k;
      if (safe_cert_key_parse(ex.c_str(), &k)) {
        const auto &w = gc.getWires(g);
        if (!w.empty() && gc.getGateType(w[0]) == gate_input) {
          auto it = gc_to_bc.find(w[0]);
          if (it != gc_to_bc.end())
            out[it->second] = StructuredDNNFBuilder::InputKey{
              std::string(k.root, k.root_len),
              std::string(k.sec, k.sec_len), k.factor };
        }
      }
    }
    for (gate_t ch : gc.getWires(g)) st.push(ch);
  }

  /* every Boolean input must be ordered */
  std::set<gate_t> bseen;
  std::stack<gate_t> bst;
  bst.push(bc_root);
  while (!bst.empty()) {
    gate_t g = bst.top(); bst.pop();
    if (!bseen.insert(g).second) continue;
    if (c.getGateType(g) == BooleanGate::IN) {
      if (out.find(g) == out.end())
        return false;
    } else {
      for (gate_t ch : c.getWires(g)) bst.push(ch);
    }
  }
  return true;
}

/**
 * @brief Flatten the per-input order keys into a total rank for the structured
 *        builder's order-only constructor.
 *
 * Sorts the certified inputs into a Prop. 4.5-consistent order -- root-class
 * value first (one independent block per value), then secondary-class value
 * (one tile per value within a block), then the shared self-join guard before
 * the payloads of its tile, then by factor -- and assigns consecutive ranks.
 * Ties (two inputs with identical keys) keep a deterministic order via the
 * input gate id, so distinct variables always get distinct ranks.  Unlike the
 * keyed (factored-sweep) constructor this makes no single-secondary-axis /
 * one-payload-per-tile assumption, so it certifies every hierarchical
 * inversion-free lineage, including the self-join-free case.
 */
static std::map<gate_t, int> inversion_free_rank(
  const std::map<gate_t, StructuredDNNFBuilder::InputKey> &keys)
{
  std::vector<std::pair<gate_t, StructuredDNNFBuilder::InputKey>> v(
    keys.begin(), keys.end());
  std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) {
    const auto &ka = a.second, &kb = b.second;
    if (ka.root != kb.root) return ka.root < kb.root;
    if (ka.sec  != kb.sec)  return ka.sec  < kb.sec;
    int ga = (ka.factor == StructuredDNNFBuilder::GUARD_FACTOR) ? 0 : 1;
    int gb = (kb.factor == StructuredDNNFBuilder::GUARD_FACTOR) ? 0 : 1;
    if (ga != gb) return ga < gb;
    if (ka.factor != kb.factor) return ka.factor < kb.factor;
    return a.first < b.first;
  });
  std::map<gate_t, int> rank;
  int r = 0;
  for (const auto &p : v) rank[p.first] = r++;
  return rank;
}

dDNNF buildInversionFreeDDNNF(pg_uuid_t token)
{
  // Compile a query certified inversion-free to its structured d-DNNF (the
  // same artefact the 'inversion-free' probability method builds), so the KC
  // surface can render / measure it.  Mirrors the dispatch in
  // probability_evaluate_internal: the per-input order keys live on the
  // GenericCircuit's annotation markers, so we go through the generic circuit
  // rather than getBooleanCircuit(token, ...) directly.
  GenericCircuit gc = getGenericCircuit(token);
  gate_t gc_root = gc.getGate(uuid2string(token));
  std::string ex = gc.getExtra(gc_root);
  if (ex.empty() || ex[0] != SAFE_CERT_EXTRA_PREFIX_RECIPE)
    throw CircuitException("compile 'inversion-free': the provenance root "
                           "carries no inversion-free certificate");
  gate_t root;
  std::unordered_map<gate_t, gate_t> gc_to_bc;
  BooleanCircuit c = getBooleanCircuit(gc, token, root, gc_to_bc);
  std::map<gate_t, StructuredDNNFBuilder::InputKey> keys;
  if (!collect_inversion_free_keys(gc, gc_root, gc_to_bc, c, root, keys))
    throw CircuitException("compile 'inversion-free': the certificate's inputs "
                           "lack per-input order markers");
  return StructuredDNNFBuilder(c, root, inversion_free_rank(keys)).dnnf();
}

// ---------------------------------------------------------------------------
// Probability-method catalog (see ProbabilityMethod.h).
//
// Each dispatch branch is a ProbabilityMethod object: chooseAndRun runs the
// cost-based chooser over the default-chain methods, and
// byName runs each explicit method.  The RV+monte-carlo special case and
// every probability-side pre-pass stay in probability_evaluate_internal.
// ---------------------------------------------------------------------------

// Forward declaration: the whole-circuit (eps,delta)-relative stopping-rule
// estimator (defined below probability_evaluate_internal) is delegated to by the
// portfolio's StoppingRuleMethod, which is defined earlier (in the method-catalog
// block).  It operates on the GenericCircuit so it serves Boolean, RV and HAVING
// circuits uniformly.
static void run_stopping_rule(GenericCircuit &gc, gate_t gc_root,
                              const MethodArgs &a, double &result,
                              std::string &actual_method);

namespace provsql {

/// Thrown by a method that gave up under its budget but learned a tighter cost
/// estimate: the chooser keeps the method, now priced by that estimate, rather
/// than dropping it, since it may still be cheaper than what remains.
class MethodRepricedException : public CircuitException {
public:
  using CircuitException::CircuitException;
};

/// Sanity bound on the number of worlds (2 per input, times the number of
/// outcomes of each multivalued block) for the auto-chosen possible-worlds
/// enumeration: above it the method drops out of the portfolio
/// so it is never *attempted* (its cost already deprioritises it, but this
/// guards against a catastrophic last-resort attempt if every cheaper method
/// failed).  The by-name call ignores it (possibleWorlds itself refuses 2^63
/// worlds or more).
/// The actual enumerate-vs-compile crossover is a cost comparison, not this bound.
static const double kMaxChosenWorlds = 1073741824.; // 2^30

/// Largest clause count for which the auto-chosen sieve (2^m inclusion-exclusion)
/// is admitted (matches BooleanCircuit::sieve's internal cap).  The by-name call
/// is unaffected.
static const size_t kSieveSanityMaxClauses = 24;

// ---------------------------------------------------------------------------
// Cost-function constants.  Each method's / feature's estimatedCost models its
// actual asymptotic complexity (see doc / the complexity table) times one of
// these constants, calibrated as described below.  Parameters (all O(1) on the
// EvalContext):
// S = circuit_size (gates), N = n_inputs, m = dnf_num_clauses_, w = tw_proxy_.
// The chooser acquires a feature only when no ready method is cheaper, so the
// per-gate constants set the order of its first steps:
//   C_dnfShape <= C_independent <= C_twProxy
// The DNF-shape walk runs first, then a read-once circuit runs 'independent'
// without paying for the treewidth proxy.  possible-worlds undercuts
// 'independent' up to N = 4 (3e-6 * 2^N < 5e-5).  compilation, the subprocess
// last resort, has the largest constant of the exact methods.
// Calibrated on this machine so that the value of each cost function is roughly
// the number of MILLISECONDS the work takes (order-of-magnitude only -- the goal
// is to know whether a cost is ~1, ~100, ~1e6 ms, not a precise fit).  See the
// calibration instrumentation (provsql.verbose_level >= 50) and doc.
static const double kCostIndependent     = 5e-5;  // O(S):                ~5e-5 * S
static const double kCostInversionFree   = 5e-5;  // O(S + N log N)       (~ independent)
static const double kCostPossibleWorlds  = 3e-6;  // O(S * 2^N):          ~3e-6 * S*2^N
static const double kCostSieve           = 1e-5;  // O(S * 2^m): ~1e-5 (rarely optimal)
// NB: w is the degeneracy LOWER bound, so 2^w under-costs tree-decomposition when
// the true treewidth exceeds it (a dense, low-degeneracy circuit can run far
// slower than predicted).  The constant is calibrated where the proxy is tight
// (tree-like circuits, where tree-decomposition is the right pick anyway).
static const double kCostTreeDecomp      = 7e-4;  // O(S * 2^w):          ~7e-4 * S*2^w
// compilation is an external knowledge compiler: a fixed subprocess startup
// plus a compile that, while it exploits structure on easy shapes (~tens of ms
// here), can struggle badly on others (the worst case is exponential).  So we do
// NOT model it as linear -- that is too optimistic; we use a pessimistic
// super-linear S^1.5 above a startup floor, keeping it a strong last resort.
static const double kCostCompilation     = 2e-3;  // ~2e-3 * S^1.5 ms ...
static const double kCostCompilationFloor= 40.0;  // ... but at least ~40 ms (startup + easy compile)
// An external compiler picked by the chooser runs for at most
// kCompilationBudgetFactor times the cost (in ms) of the next-best method, and
// for at least kCompilationMinLimitMs, the time a compiler takes to start and
// answer on an easy circuit, with some margin.
static const double kCompilationBudgetFactor = 10.;
static const double kCompilationMinLimitMs   = 400.;
static const double kCostDnfShapeFeature = 2e-6;  // O(S):                ~2e-6 * S
static const double kCostTwProxyFeature  = 3e-4;  // O(S):                ~3e-4 * S
// Approximate portfolio members (relative & additive paths).  Their cost has the
// sample-budget term C = ln(2/delta)/eps^2 times per-sample O(S) work, but the
// CONSTANT is PESSIMISTIC by design: measurement showed the runtimes depend on the
// result probability p and the clause structure -- NOT static features (the same
// lesson as the d-tree).  karp-luby moved 14x (4 -> 52 ms on one DNF) purely with
// p; the stopping rule's Dagum 1/p factor (it draws ~1/p worlds) took a rare-event
// (p~0.06) circuit to 120-470 ms where a p~1 model predicts ~10.  A single
// constant cannot be accurate across p, so these are upper bounds.  The stopping
// rule is priced on a pilot sample instead (Feature::SamplingPilot), which gives
// an idea of p unless it is small; the upper bound remains otherwise.  The chooser
// then does not UNDER-price a sampler and pick a slow one: it prefers the
// delta-independent d-tree (no 1/p, deterministic) and exact-when-cheaper, and
// falls to a sampler when they are expected to take longer.  Net ordering: a
// cheap exact method (independent ~5e-5*S, a tiny-m sieve) underbids the
// estimators so the path returns EXACT; a DNF approximation goes to the d-tree;
// only a hard non-DNF approximation reaches the samplers.
static const double kCostMonteCarlo      = 1e-5;  // additive:     ~1e-5 * S * C  (p-independent, the clean one)
static const double kCostStoppingRule    = 1e-3;  // relative univ: ~1e-3 * S * C  (pessimistic: covers the 1/p rare-event blow-up)
// ... unless a pilot sample gives an idea of both p and the gates read per world:
// the expected time is then known within a small factor, ~8e-6 ms per gate read.
static const double kCostSamplingVisit   = 8e-6;
static const unsigned kPilotSamples      = 256;
static const unsigned kPilotMinSuccesses = 10;
// Never less than this: a deterministic method gets the time to answer an easy
// circuit, as its certified or exact result is worth a few ms.
static const double kCostSamplingFloor   = 5.;
static const double kCostKarpLuby        = 3e-6;  // relative DNF:  ~3e-6 * S * m * C (pessimistic: covers the p-dependent slow case)
static const double kCostDTreeExact      = 3e-4;  // d-tree exact:  ~3e-4 * S * m (memoised Shannon; pessimistic vs tree-decomp on low tw)
static const double kCostDTreeApprox     = 4e-4;  // d-tree approx: ~4e-4 * S / eps, DELTA-INDEPENDENT (deterministic -> overtakes samplers as delta shrinks)
// d-tree's general (non-DNF) path computes the input footprint of every gate,
// up to S * N set entries, which the per-node constants above leave out: ~1e-5
// ms an entry on small circuits, rising to ~7e-5 where the sets no longer fit in
// memory (measured: ~465M entries, 18.6 GB, in 32 s on a 5.3M-gate circuit of
// 3,480 inputs).
static const double kCostDTreeFootprint  = 1e-5;
// Speculative-execution budget conversion: ms per d-tree subproblem (recursion
// entry).  The chooser's budget is in ms (the next-best method's cost); the
// d-tree counts subproblems, so budget_steps = budget_ms / (ms per subproblem).
// The two recursions have different per-step cost (calibrated on the bench): the
// monotone-DNF clause path pays an O(m^2) subsumption sweep per node (~1.4e-3
// ms/step), the general circuit path only a footprint componentise + pivot scan
// (~5e-4 ms/step).  Using the right one keeps the budget honest -- a single
// (smaller) constant under-charged the DNF path and let it run well past the
// fallback's cost instead of bailing.
// Recursions on cyclic data: the BoolExpr translation expands each cyclic
// component of k rows into k-1 rounds over its terms (see solveFixSystem), about
// 2 * (k-1) * terms gates, built at ~1.8e-4 ms a gate (measured on a grid of 900
// rows and 3,480 terms).  Past kMaxBooleanExpansion gates, the expansion does not
// fit in memory and is refused; the samplers solve the system in each world
// instead, at a per-world cost of the order of the circuit itself.
static const double kCostBooleanExpansion = 1.8e-4;
static const double kMaxBooleanExpansion  = 1e8;
static const double kCostDTreeMsPerStepDnf      = 1.4e-3;
static const double kCostDTreeMsPerStepGeneral  = 5e-4;

/// 2^k with the exponent clamped to keep the cost finite (a clamped exponent
/// still sorts the method dead last -- it is then a guaranteed fall-through).
static double pow2_clamped(size_t k)
{
  return std::ldexp(1.0, static_cast<int>(std::min<size_t>(k, 60)));
}

/// Per-evaluation circuit state threaded to a method's evaluate().  The Boolean
/// view @c c is built once in probability_evaluate_internal; methods that need
/// the multivalued rewrite trigger it (idempotently) through this context, so
/// the rewrite fires exactly for the methods that need it.
struct EvalContext {
  // Generic-circuit state is needed only by the methods that consult the
  // original circuit (inversion-free, stopping-rule); the d-D-construction
  // portfolio (chooseAndBuildDD / makeDDAuto) works off the Boolean view alone,
  // so these are pointers a Boolean-only caller can leave null.
  GenericCircuit *gc;
  gate_t gc_root;
  pg_uuid_t token;
  BooleanCircuit &c;
  gate_t gate;
  std::unordered_map<gate_t, gate_t> *gc_to_bc;
  bool inv_free_cert;
  const std::string &args;
  bool explicitly_named;            ///< invoked via byName (vs the default chain)
  size_t n_inputs = 0;              ///< input count N (O(1) cost feature)
  size_t circuit_size = 0;          ///< gate count S, the circuit-size parameter (O(1))
  /// Speculative-execution budget: the estimated cost (in the chooser's ms-ish
  /// units) of the next-cheapest admissible method.  A budget-aware method
  /// (the d-tree, tree-decomposition) stops once its own work would exceed this
  /// and throws @c MethodRepricedException, so the chooser re-ranks it at a higher
  /// cost and tries the next method -- keeping wasted work within a constant
  /// factor of what the method finally spends.  Infinity = no budget (the method is the last resort,
  /// or budgeting is off).
  double cost_budget = std::numeric_limits<double>::infinity();
  /// Cost of an evaluation outside this Boolean view (sampling the equation
  /// systems of a recursion directly): the chooser gives up, throwing, rather
  /// than run a method or acquire a feature dearer than it.  Infinity = none.
  double outside_cost = std::numeric_limits<double>::infinity();
  bool multivalued_rewritten = false;
  std::string actual_method;
  bool linked_group = false;
  bool fold_component = false;

  /// Whether the caller falls back to sampling when no method applies: the
  /// methods of last resort (of infinite cost) are then left out.
  bool sampling_fallback = false;
  /// Pilot sample of the circuit (Feature::SamplingPilot); empty until drawn.
  SamplingPilot pilot;
  bool pilot_computed_ = false;

  /// The circuit before the multivalued rewrite, if there were blocks to
  /// rewrite.
  std::unique_ptr<BooleanCircuit> native;
  mutable double nb_worlds_ = -1.;

  /// Number of possible worlds, multivalued blocks being enumerated natively.
  double nbWorlds() const {
    if(nb_worlds_ < 0.)
      nb_worlds_ = c.getNbPossibleWorlds();
    return nb_worlds_;
  }

  /// The circuit with its multivalued blocks, whether or not they have been
  /// rewritten in @c c.
  const BooleanCircuit &nativeCircuit() const {
    return native ? *native : c;
  }

  void ensureMultivaluedRewritten() {
    if(!multivalued_rewritten) {
      // possible-worlds and d-tree handle the blocks natively: keep the circuit
      // for them, where they could still be chosen.
      if(!explicitly_named && c.hasMultivaluedGates())
        native = std::make_unique<BooleanCircuit>(c);
      c.rewriteMultivaluedGates();
      multivalued_rewritten = true;
    }
  }

  // Cached DNF-shape feature: just (is-DNF, clause count) via the cheap
  // dnfShapeInfo -- O(circuit), NO per-clause supports.  The chooser ranks sieve
  // from this; the supports (potentially O(m*N)) are built only if sieve /
  // karp-luby actually runs, inside their evaluate().
  mutable bool dnf_computed_ = false;
  mutable bool dnf_ok_ = false;
  /// The same, with alternatives of multivalued blocks allowed as leaves.
  mutable bool dnf_multivalued_ok_ = false;
  mutable std::size_t dnf_num_clauses_ = 0;

  void ensureDnfShape() const {
    if(!dnf_computed_) {
      bool multivalued = false;
      dnf_multivalued_ok_ =
        nativeCircuit().dnfShapeInfo(gate, dnf_num_clauses_, &multivalued);
      dnf_ok_ = dnf_multivalued_ok_ && !multivalued;
      dnf_computed_ = true;
    }
  }

  // Cached treewidth proxy: a cheap degeneracy lower bound and the max degree
  // (both from one O(V+E) pass; see TreeDecomposition::degeneracyLowerBound),
  // computed once when the chooser is about to consider tree-decomposition.
  mutable bool tw_computed_ = false;
  mutable unsigned tw_proxy_ = 0;
  /// Lower bound on the d-tree's cost, raised each time it overruns a budget.
  double dtree_cost_floor_ = 0.;
  /// Lower bound on tree-decomposition's cost, raised when the parts it
  /// builds (islands, folded groups, residual) overrun a budget together.
  double treedec_cost_floor_ = 0.;
  /// Cost of the parts tree-decomposition has built in the current attempt.
  double treedec_spent_ = 0.;
  /// Lower bound on compilation's cost, raised when the external compiler
  /// is stopped for running past its time limit.
  double compilation_cost_floor_ = 0.;
  /// Time, in ms, the external compiler has run in the current attempt.
  double compilation_spent_ms_ = 0.;
  mutable unsigned tw_max_degree_ = 0;

  void ensureTreewidthProxy() const {
    if(!tw_computed_) {
      tw_proxy_ = TreeDecomposition::degeneracyLowerBound(c, tw_max_degree_);
      tw_computed_ = true;
    }
  }

  // --- Feature framework (see ProbabilityMethod.h) ---------------------------
  // The chooser acquires non-free features lazily; these model their cost and
  // perform the acquisition.

  /// Heuristic acquisition cost of @p f, in the same work units as a method's
  /// estimatedCost (so the chooser can compare "run this method" against
  /// "acquire this feature").
  double featureCost(Feature f) const {
    switch(f) {
    case Feature::DnfShape:
      return kCostDnfShapeFeature * static_cast<double>(circuit_size);  // O(S)
    case Feature::TreewidthProxy:
      return kCostTwProxyFeature * static_cast<double>(circuit_size);   // O(S)
    case Feature::SamplingPilot:
      return kCostSamplingVisit * static_cast<double>(circuit_size) * kPilotSamples;
    }
    return 0.;
  }

  bool hasFeature(Feature f) const {
    switch(f) {
    case Feature::DnfShape: return dnf_computed_;
    case Feature::TreewidthProxy: return tw_computed_;
    case Feature::SamplingPilot: return pilot_computed_;
    }
    return true;
  }

  void acquireFeature(Feature f) {
    switch(f) {
    case Feature::DnfShape: ensureDnfShape(); break;
    case Feature::TreewidthProxy: ensureTreewidthProxy(); break;
    case Feature::SamplingPilot: ensureSamplingPilot(); break;
    }
  }

  /// Draw the pilot sample.  A circuit the sampler does not support is left
  /// without one: the stopping rule will report it, if tried.
  void ensureSamplingPilot() {
    if(pilot_computed_)
      return;
    pilot_computed_ = true;
    if(gc == nullptr)
      return;
    try {
      pilot = samplingPilot(*gc, gc_root, kPilotSamples);
    } catch(const CircuitException &) {
      if(provsql_interrupted)
        throw;
    }
  }
};

namespace {

/// The planner-time route that produced @p root's circuit, read back from the
/// route tag the route stamped there (see @c provsql_route).  Three rewrites --
/// the safe-query read-once rewriter, the joint-width UCQ compiler and the
/// reachability compiler -- replace a query's ordinary lineage with a circuit
/// of their own, which they then hand to this dispatcher; the tag is what tells
/// them apart here, since all three are evaluated by the same
/// @c independentEvaluation sweep and would otherwise all report 'independent'.
///
/// Transparent @c gate_annotation wrappers (inversion-free certificate / order
/// keys) are skipped: they sit *above* the route's root.  A tag is only read
/// off the route's own root gate -- a circuit that combines route output with
/// further provenance is no longer that route's circuit and reports as the
/// ordinary evaluation it is.
provsql_route rootRoute(const GenericCircuit *gc, gate_t root)
{
  if(gc == nullptr)
    return PROVSQL_ROUTE_NONE;

  gate_t g = root;
  // Bounded walk: transparent annotation wrappers never nest deeply, and the
  // bound keeps a malformed circuit from looping here.  A wrapper whose text
  // names a route ("route:<name>") is the route's own marker on the root it
  // produced (see wrapRoute in CertifiedDDMaterialize.cpp).
  for(unsigned i = 0; i < 8; ++i) {
    if(gc->getGateType(g) != gate_annotation || gc->getWires(g).size() != 1)
      break;
    const std::string text = gc->getExtra(g);
    if(text.rfind("route:", 0) == 0) {
      const std::string name = text.substr(6);
      for(auto r : {PROVSQL_ROUTE_SQ_REWRITE, PROVSQL_ROUTE_BOUNDED_JW,
                    PROVSQL_ROUTE_REACHABILITY})
        if(name == provsql_route_name(r))
          return r;
      return PROVSQL_ROUTE_NONE;
    }
    g = gc->getWires(g)[0];
  }

  // The tag on the gate itself: info1 of a route's gate_assumed wrapper, or,
  // for circuits stored before the route went on an annotation wrapper,
  // info2 of the materialised root (info1 being its d-D certificate).
  const auto [info1, info2] = gc->getInfos(g);
  const unsigned tag =
    gc->getGateType(g) == gate_assumed ? info1
    : (info1 == DNNF_CERT_INFO ? info2 : 0u);

  switch(tag) {
  case PROVSQL_ROUTE_SQ_REWRITE:   return PROVSQL_ROUTE_SQ_REWRITE;
  case PROVSQL_ROUTE_BOUNDED_JW:  return PROVSQL_ROUTE_BOUNDED_JW;
  case PROVSQL_ROUTE_REACHABILITY: return PROVSQL_ROUTE_REACHABILITY;
  default:                         return PROVSQL_ROUTE_NONE;
  }
}

/// Exact, linear sweep over a read-once circuit or certified d-D islands.  Throws
/// on an input shared outside what the certificates license, which the chooser
/// catches to move on to the next method.
class IndependentMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "independent"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool inDefaultChain() const override { return true; }
  // Interprets a mulinput (BID) block natively -- summing the mutually-exclusive
  // alternatives -- so it must see the raw circuit, not the Boolean rewrite.
  bool handlesMultivalued() const override { return true; }
  // O(S): one memoised linear pass over the circuit.
  double estimatedCost(const EvalContext &ctx, const Tolerance &) const override {
    return kCostIndependent * static_cast<double>(ctx.circuit_size);
  }
  // A route-tagged root is served by that route's own method (same sweep,
  // reported under the route's name), so the four stay mutually exclusive in
  // the chooser instead of racing on an identical cost.  byName ignores this,
  // keeping explicit 'independent' available on any circuit as the escape
  // hatch that names the computation rather than its producer.
  bool applicable(const EvalContext &ctx, const Tolerance &) const override {
    return !ctx.linked_group
           && rootRoute(ctx.gc, ctx.gc_root) == PROVSQL_ROUTE_NONE;
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    double r = ctx.c.independentEvaluation(ctx.gate);
    ctx.actual_method = "independent";
    return r;
  }
};

/**
 * @brief Shared base of the three planner-time route methods.
 *
 * Circuit production and evaluation are separate steps -- the route runs in the
 * planner, the evaluation here -- so the circuit itself is the channel between
 * them: the route stamps its tag on the root it produces (@c provsql_route) and
 * @c applicable() reads it back.  This is the @c mobius / @c inversion-free
 * pattern: a first-class, by-name-invocable catalog method gated on a feature
 * of the provenance root.
 *
 * All three evaluate by @c independentEvaluation, which is not one algorithm
 * but two: a plain read-once sweep for the safe-query rewriter's circuit, and
 * the certified-island sweep (@c BooleanCircuit::evaluateCertifiedIsland, over
 * gates carrying @c DNNF_CERT_INFO) for the two compiled d-Ds.  What the method
 * name adds over @c independent is which of the three produced the circuit.
 */
class RouteMethod : public ProbabilityMethod {
public:
  RouteMethod(provsql_route route, std::string name, std::string requirement)
    : route_(route), name_(std::move(name)),
      requirement_(std::move(requirement)) {}

  std::string name() const override { return name_; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool inDefaultChain() const override { return true; }
  // Same raw-circuit requirement as 'independent': a route's d-D can carry a
  // mulinput (BID) block the rewrite would dissolve.
  bool handlesMultivalued() const override { return true; }
  // O(S), exactly 'independent' -- it IS that sweep.
  double estimatedCost(const EvalContext &ctx, const Tolerance &) const override {
    return kCostIndependent * static_cast<double>(ctx.circuit_size);
  }
  bool applicable(const EvalContext &ctx, const Tolerance &) const override {
    return rootRoute(ctx.gc, ctx.gc_root) == route_;
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    // Named explicitly on an untagged root: report the missing precondition
    // rather than silently evaluating as something else (as 'mobius' and
    // 'inversion-free' do).
    if(ctx.explicitly_named && rootRoute(ctx.gc, ctx.gc_root) != route_)
      provsql_error("method '%s' requires %s", name_.c_str(),
                    requirement_.c_str());
    double r = ctx.c.independentEvaluation(ctx.gate);
    ctx.actual_method = name_;
    return r;
  }

private:
  const provsql_route route_;
  const std::string name_;
  const std::string requirement_;
};

/// Exact, structured d-DNNF over an inversion-free certificate.
class InversionFreeMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "inversion-free"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool inDefaultChain() const override { return true; }
  // O(S + N log N): linear structured-d-DNNF build + sorting the per-input keys.
  double estimatedCost(const EvalContext &ctx, const Tolerance &) const override {
    const double N = static_cast<double>(ctx.n_inputs);
    return kCostInversionFree
           * (static_cast<double>(ctx.circuit_size) + N * std::log2(N < 2 ? 2. : N));
  }
  bool applicable(const EvalContext &ctx, const Tolerance &) const override {
    // In the default chain: only when the certificate is present and the
    // kill-switch is on.  byName ignores applicable() and enforces the explicit
    // rules (hard errors) in evaluate().
    return ctx.inv_free_cert && provsql_inversion_free;
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    if(ctx.explicitly_named && !ctx.inv_free_cert)
      provsql_error("method 'inversion-free' requires an inversion-free "
                    "certificate on the provenance root (none is attached "
                    "to the rows of a join that merges no rows and uses no "
                    "relation twice: 'independent' applies to them)");
    std::map<gate_t, StructuredDNNFBuilder::InputKey> keys;
    if(!collect_inversion_free_keys(*ctx.gc, ctx.gc_root, *ctx.gc_to_bc, ctx.c,
                                    ctx.gate, keys)) {
      if(ctx.explicitly_named)
        provsql_error("method 'inversion-free': the provenance root carries a "
                      "certificate but its inputs lack per-input order markers");
      // Chooser mode: fall through to the next method.
      throw CircuitException("inversion-free: inputs lack per-input order "
                             "markers");
    }
    double r = StructuredDNNFBuilder(ctx.c, ctx.gate, inversion_free_rank(keys))
                 .probability();
    ctx.actual_method = "inversion-free";
    return r;
  }
};

/// The safe-UCQ Möbius-inversion route's evaluation method.  Modelled on
/// 'inversion-free' -- a first-class, by-name-invocable catalog method in the
/// default chain, gated by a feature of the provenance root -- rather than a
/// terminal special-case.  A @c gate_mobius root is a signed combination
/// @f$\sum_i c_i\,P(\text{child}_i)@f$ over certified-independent islands,
/// evaluated by a single linear sweep (@c mobiusProbabilityImpl).  Because that
/// root is not a Boolean gate the circuit never becomes a @c BooleanCircuit, so
/// the dispatcher routes a @c gate_mobius-rooted token straight here (see
/// @c probability_evaluate_internal); @c applicable() also keeps it out of the
/// ordinary chain for Boolean circuits.
class MobiusMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "mobius"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool inDefaultChain() const override { return true; }
  // Linear sweep over the certified-independent islands (the per-element
  // probabilities are read-once); same order as 'independent'.
  double estimatedCost(const EvalContext &ctx, const Tolerance &) const override {
    return kCostIndependent * static_cast<double>(ctx.circuit_size);
  }
  bool applicable(const EvalContext &ctx, const Tolerance &) const override {
    return ctx.gc != nullptr
           && ctx.gc->getGateType(ctx.gc_root) == gate_mobius;
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    if(ctx.gc == nullptr || ctx.gc->getGateType(ctx.gc_root) != gate_mobius)
      provsql_error("method 'mobius' requires a Möbius-route token (a "
                    "gate_mobius signed-combination root)");
    ctx.actual_method = "mobius";
    return mobiusProbabilityImpl(ctx.token);
  }
};

/// Whether a provsql.prob_cache / provsql.idp_fold setting applies to this
/// evaluation: 'auto' covers the methods ProvSQL chooses, so that a method
/// called by name runs as named; 'on' covers that call too.
static bool evalOptActive(int setting, const EvalContext &ctx)
{
  return setting == PROVSQL_EVAL_OPT_ON
         || (setting == PROVSQL_EVAL_OPT_AUTO && !ctx.explicitly_named);
}

/// Shared evaluate() of the d-DNNF-producing methods: build through the fold
/// and the cache where they apply, and report what actually ran.  @p builder
/// names the method as its cache entries record it; a call by name is answered
/// only from an entry of that builder.
template<typename BuildOn>
static double evaluateViaDD(EvalContext &ctx, const std::string &builder,
                            BuildOn buildOn)
{
  const bool cache = evalOptActive(provsql_prob_cache, ctx);
  const bool fold = evalOptActive(provsql_idp_fold, ctx) && !ctx.fold_component;
  if(!(cache || fold) || !probCacheEligible(ctx.c, ctx.gate))
    return buildOn(ctx.c, ctx.gate, ctx).probabilityEvaluation();

  ProbCacheReport report;
  ProbCacheOptions options;
  options.use_cache = cache;
  options.fold = fold;
  if(ctx.explicitly_named)
    options.required_builder = builder;
  options.last_builder = [&ctx]() { return ctx.actual_method; };
  options.report = &report;
  const double p = probCachedProbability(
    ctx.c, ctx.gate,
    [&](const BooleanCircuit &cc, gate_t g) { return buildOn(cc, g, ctx); },
    nullptr, options);
  ctx.actual_method = report.describe();
  return p;
}

// makeDD's internal interpret-as-dd -> tree-decomposition -> compiler ladder is
// lifted here into three first-class catalog members, so the chooser can see
// and rank the three most cost-divergent exact compilers (linear / treewidth-
// bounded / external subprocess) instead of one opaque "compilation" blob, and
// last_eval_method reports the route actually taken.  makeDD / makeDDByName stay
// for their dD-artifact callers (shapley, compile_to_ddnnf, ddnnf_stats).

/// Exact, interpret the circuit directly as a d-DNNF and read off the
/// probability.  By-name only -- deliberately NOT in the default chain: for a
/// probability *number* this is redundant with (indeed strictly weaker than)
/// 'independent'.  interpretAsDD treats OR as independent-OR (De Morgan over a
/// decomposable AND), AND as a product, and throws "Not an independent circuit"
/// on a shared input -- exactly independentEvaluation's computation -- while
/// also rejecting the multivalued inputs and 0/1 constants that 'independent'
/// accepts.  'independent' performs the same computation at the same cost, so this
/// would be dead in the chain.  Kept as an explicit method for parity with the
/// dD-artifact surfaces / debugging.
class InterpretAsDdMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "interpret-as-dd"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool producesDD() const override { return true; }
  // O(S), the same cost as 'independent' -- for a probability *number* this IS
  // independentEvaluation (interpretAsDD treats OR as independent-OR, AND as a
  // product, throws on a shared input), which is why it stays out of the
  // probability default chain.  In the d-D portfolio it is the cheapest route
  // and the artifact-producing twin of 'independent' (which yields no d-DNNF),
  // so it must carry this cost to be ranked first by chooseAndBuildDD.
  double estimatedCost(const EvalContext &ctx, const Tolerance &) const override {
    return kCostIndependent * static_cast<double>(ctx.circuit_size);
  }
  dDNNF buildDD(EvalContext &ctx) const override {
    dDNNF dd = ctx.c.interpretAsDD(ctx.gate);
    ctx.actual_method = "interpret-as-dd";
    return dd;
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    return buildDD(ctx).probabilityEvaluation();
  }
};

/// Exact d-DNNF via min-fill tree decomposition.  Default-chain member (after
/// inversion-free) and by-name "tree-decomposition".  Throws above the treewidth
/// bound: in the chain that falls through to compilation; an explicit call
/// errors with the treewidth message (mirroring makeDD).
class TreeDecompositionMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "tree-decomposition"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool inDefaultChain() const override { return true; }
  bool producesDD() const override { return true; }
  // Cost/applicability are gated by a cheap degeneracy lower bound on the
  // treewidth: if it already exceeds the build's MAX_TREEWIDTH, the bounded
  // min-fill build would certainly fail, so the method is ruled out (skipped
  // before the costly attempt).  Otherwise the d-DNNF cost is exponential in the
  // treewidth; tw_proxy_ is a lower bound, so 2^tw_proxy * n is an optimistic
  // lower bound on the real cost (the build can still fail if the true treewidth
  // turns out above the bound -- the implicit half of the feature).
  std::vector<Feature> requiredFeatures(const Tolerance &) const override {
    return {Feature::TreewidthProxy};
  }
  bool applicable(const EvalContext &ctx, const Tolerance &) const override {
    return ctx.tw_proxy_ <= static_cast<unsigned>(TreeDecomposition::MAX_TREEWIDTH);
  }
  // O(S * 2^w): the d-DNNF is exponential in the treewidth (lower-bounded by the
  // degeneracy proxy w), and the min-fill build is poly and bounded by the S
  // factor.  NB an earlier model multiplied in the max degree Delta^2 to charge
  // the build's per-step fill-in -- but for a DNF the root OR's fan-in IS the
  // clause count, so Delta^2 exploded (a 300-clause DNF -> Delta=300 -> cost
  // ~90000x too high) and the chooser fled a 7 ms tree-decomposition for a
  // 1900 ms compilation.  The build is fast even at high fan-in (measured), so
  // Delta is dropped; 2^w (capped at the MAX_TREEWIDTH applicability bound) is
  // the real cost driver.
  double estimatedCost(const EvalContext &ctx, const Tolerance &) const override {
    return std::max(ctx.treedec_cost_floor_,
                    kCostTreeDecomp * static_cast<double>(ctx.circuit_size)
                    * pow2_clamped(ctx.tw_proxy_));
  }
  /// Thrown by buildOn when a part of the circuit has no tree decomposition
  /// of width MAX_TREEWIDTH that min-fill can find.
  struct PartOutOfReach {};

  /// Builds the d-DNNF of @p cc below @p g: the circuit of @p ctx, or one
  /// of the parts it is evaluated in (an island, a folded group, the
  /// residual).  The parts of one attempt share the budget of @p ctx, each
  /// being charged to @c treedec_spent_.
  static dDNNF buildOn(const BooleanCircuit &cc, gate_t g, EvalContext &ctx) {
    const bool whole = &cc == &ctx.c;
    // On the chooser's path, the cost is bounded by the next-best method's.
    // A by-name call keeps the full MAX_TREEWIDTH bound.
    const bool budgeted = !ctx.explicitly_named && std::isfinite(ctx.cost_budget);
    const double size = whole ? static_cast<double>(ctx.circuit_size)
                              : static_cast<double>(cc.getNbGates());
    const double remaining = ctx.cost_budget - ctx.treedec_spent_;
    unsigned width_cap = TreeDecomposition::MAX_TREEWIDTH;
    try {
      // Stop the min-fill build as soon as a bag shows the width it would
      // take to exceed what is left of the budget (the degeneracy proxy that
      // priced the method is only a lower bound, and the build of a large
      // circuit is slow).
      if(budgeted) {
        const double ratio = remaining / (kCostTreeDecomp * size);
        const double w = ratio >= 1. ? std::floor(std::log2(ratio)) : 0.;
        width_cap = static_cast<unsigned>(
          std::min<double>(w, TreeDecomposition::MAX_TREEWIDTH));
      }
      TreeDecomposition td(cc, width_cap);
      // Speculative execution: the (poly) min-fill build has now discovered the
      // EXACT treewidth, where the cost estimate above used only the degeneracy
      // LOWER bound (which under-costs).  Before paying the exponential d-DNNF
      // build, recompute the real cost from the discovered width; if it exceeds
      // what is left of the budget, bail so the chooser re-ranks the method at
      // the cost now known -- the build's own MAX_TREEWIDTH cap is the hard
      // ceiling, this is the competitive refinement.
      const double real_cost = kCostTreeDecomp * size
        * pow2_clamped(td.getTreewidth());
      if(budgeted && real_cost > remaining) {
        if(whole)
          ctx.tw_proxy_ = std::max(ctx.tw_proxy_,
                                   static_cast<unsigned>(td.getTreewidth()));
        reprice(ctx, real_cost,
                "tree-decomposition: discovered treewidth exceeds the budget");
      }
      dDNNF dd = dDNNFTreeDecompositionBuilder{cc, g, td}.build();
      ctx.treedec_spent_ += real_cost;
      ctx.actual_method = "tree-decomposition";
      return dd;
    } catch(TreeDecompositionException &) {
      if(ctx.explicitly_named && whole)
        provsql_error("Treewidth greater than %u",
                      TreeDecomposition::MAX_TREEWIDTH);
      if(ctx.explicitly_named)
        throw PartOutOfReach();
      if(whole) {
        // The build needs a width above the cap, which raises the bound that
        // prices the method.  It competes again at that price, and drops out
        // of the portfolio through applicable() once above MAX_TREEWIDTH.
        ctx.tw_proxy_ = std::max(ctx.tw_proxy_, width_cap + 1);
        throw MethodRepricedException(
          "tree-decomposition: treewidth above the bound");
      }
      // No decomposition of width MAX_TREEWIDTH was found for this part.
      // That does not rule the method out: min-fill is a heuristic, and may
      // do better on the whole circuit than on one of its parts.
      if(width_cap >= static_cast<unsigned>(TreeDecomposition::MAX_TREEWIDTH))
        throw PartOutOfReach();
      reprice(ctx, kCostTreeDecomp * size * pow2_clamped(width_cap + 1),
              "tree-decomposition: treewidth above the bound");
    }
  }
  /// Leaves the attempt for the chooser to rank the method again, at the
  /// cost now known: what the parts built so far took, plus @p part_cost
  /// for the one that does not fit.  That is above the budget, hence above
  /// the estimate the method was picked on, so each retry raises the floor
  /// and this terminates.
  [[noreturn]] static void reprice(EvalContext &ctx, double part_cost,
                                   const char *why) {
    ctx.treedec_cost_floor_ =
      std::max(ctx.treedec_cost_floor_, ctx.treedec_spent_ + part_cost);
    throw MethodRepricedException(why);
  }
  dDNNF buildDD(EvalContext &ctx) const override {
    ctx.treedec_spent_ = 0.;
    return buildOn(ctx.c, ctx.gate, ctx);
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    ctx.treedec_spent_ = 0.;
    try {
      return evaluateViaDD(ctx, "tree-decomposition", buildOn);
    } catch(PartOutOfReach &) {
      // Splitting the circuit into islands or folded groups left a part
      // the method cannot build.  Build the circuit whole, as is done when
      // neither the cache nor the fold applies: what the parts already
      // took stays charged to the budget.
      return buildOn(ctx.c, ctx.gate, ctx).probabilityEvaluation();
    }
  }
};

/// Exact d-DNNF via an external knowledge compiler (d4 / c2d / minic2d / dsharp,
/// or a KCMCP server).  Default-chain terminal (after tree-decomposition) and
/// by-name "compilation".  An empty compiler argument auto-selects the
/// highest-preference available compiler (provsql.fallback_compiler / registry);
/// a non-empty @c args names the compiler and its options.
class CompilationMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "compilation"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool inDefaultChain() const override { return true; }
  bool producesDD() const override { return true; }
  // Subprocess: a fixed startup plus a compile that exploits structure on easy
  // shapes but can struggle badly on others.  Modelled as the pessimistic
  // max(startup_floor, slope * S^1.5) ms of kCostCompilation, so that on a large
  // circuit an approximation's bounded cost undercuts it.  (It is the last
  // resort: cheaper in-process methods, when they apply, undercut it; when none
  // does, it is the only candidate and runs regardless.)
  double estimatedCost(const EvalContext &ctx, const Tolerance &) const override {
    const double s = static_cast<double>(ctx.circuit_size);
    return std::max(ctx.compilation_cost_floor_,
                    std::max(kCostCompilationFloor,
                             kCostCompilation * s * std::sqrt(s)));
  }
  static dDNNF buildOn(const BooleanCircuit &cc, gate_t g, EvalContext &ctx) {
    // On a chooser path (exact / relative / additive) ctx.args carries the
    // path's TOLERANCE string (epsilon=...,delta=...), not a compiler name, so
    // auto-select the compiler.  Only a by-name 'compilation' call passes an
    // explicit compiler in ctx.args.  (Without this, a relative/additive request
    // makes compilation try to use "epsilon=...,delta=..." as a compiler name,
    // which throws -- silently dropping compilation from the chooser and sending
    // the request to a worse method.)
    const std::string compiler =
      ctx.explicitly_named ? ctx.args : std::string();
    std::string used;
    // On the chooser's path, the compiler is held to the cost of the
    // next-best method: unlike the in-process methods it cannot tell that
    // it is overrunning, so it is stopped from outside, after
    // kCompilationBudgetFactor times that cost in ms (the same margin as the
    // d-tree's, for the cost being an estimate of the time, not the time),
    // and repriced at the time it is now known to exceed.  The parts of one
    // attempt (islands, folded groups, residual) share the limit.  A by-name
    // call, or compilation as the last method standing, has no limit.
    const bool budgeted = !ctx.explicitly_named && std::isfinite(ctx.cost_budget);
    const double limit_ms =
      std::max(kCompilationMinLimitMs,
               kCompilationBudgetFactor * ctx.cost_budget);
    const auto reprice = [&](const char *why) {
      ctx.compilation_cost_floor_ =
        std::max(ctx.compilation_cost_floor_, limit_ms);
      throw MethodRepricedException(why);
    };
    if(budgeted && ctx.compilation_spent_ms_ >= limit_ms)
      reprice("compilation: time limit reached");
    const auto t0 = std::chrono::steady_clock::now();
    dDNNF dd;
    try {
      ExternalToolTimeLimit limit(
        budgeted ? limit_ms - ctx.compilation_spent_ms_ : 0.);
      dd = cc.compilation(g, compiler, &used);
    } catch(ExternalToolTimeout &e) {
      reprice(e.what());
    }
    ctx.compilation_spent_ms_ += std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - t0).count();
    // Report WHICH compiler ran (e.g. "compilation:d4"), not just "compilation":
    // on a chooser path the tool is auto-selected, so the bare label hid it.
    ctx.actual_method = used.empty() ? "compilation" : "compilation:" + used;
    return dd;
  }
  dDNNF buildDD(EvalContext &ctx) const override {
    ctx.compilation_spent_ms_ = 0.;
    return buildOn(ctx.c, ctx.gate, ctx);
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    ctx.compilation_spent_ms_ = 0.;
    // A call by name is answered from the cache only by the compiler it
    // names (resolved here, which also rejects an unknown one up front).
    std::string builder = "compilation";
    if(ctx.explicitly_named)
      builder += ":" + BooleanCircuit::checkCompiler(ctx.args);
    return evaluateViaDD(ctx, builder, buildOn);
  }
};

/// Exact, naive 2^N enumeration.  In the default chain for small circuits only
/// (cheap exact, preferred over tree-decomposition / compilation when N is
/// small); always available by name.
class PossibleWorldsMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "possible-worlds"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool inDefaultChain() const override { return true; }
  // O(S * W): enumerate the W worlds, evaluate the circuit (O(S)) in each.
  // W is 2^N on a circuit of N independent inputs.
  double estimatedCost(const EvalContext &ctx, const Tolerance &) const override {
    return kCostPossibleWorlds * static_cast<double>(ctx.circuit_size)
           * ctx.nbWorlds();
  }
  bool applicable(const EvalContext &ctx, const Tolerance &) const override {
    return ctx.n_inputs > 0 && ctx.nbWorlds() <= kMaxChosenWorlds;
  }
  // Multivalued blocks are enumerated alternative by alternative.
  bool handlesMultivalued() const override { return true; }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    // Only flag ignored args for an EXPLICIT `possible-worlds` request; when the
    // chooser auto-picks it on a relative/additive path, the args carry the path's
    // (eps,delta) tolerance, which an exact method legitimately ignores.
    if(ctx.explicitly_named && !ctx.args.empty())
      provsql_warning("Argument '%s' ignored for method possible-worlds",
                      ctx.args.c_str());
    double r = ctx.nativeCircuit().possibleWorlds(ctx.gate);
    ctx.actual_method = "possible-worlds";
    return r;
  }
};

/// Additive Monte Carlo (the non-RV path; the RV path is handled directly on
/// the GenericCircuit in probability_evaluate_internal before the catalog).
class MonteCarloMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "monte-carlo"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Additive; }
  // Additive portfolio member: the universal fixed-sample estimator on the Boolean
  // view, serving the 'additive' path (and any-name).
  bool inDefaultChain() const override { return true; }
  bool isDeterministic() const override { return false; } // (eps,delta) sampler
  // O(S / eps^2 * ln(1/delta)) -- Hoeffding, p-independent.
  double estimatedCost(const EvalContext &ctx, const Tolerance &tol) const override {
    if(tol.epsilon <= 0.) return std::numeric_limits<double>::infinity();
    return kCostMonteCarlo * static_cast<double>(ctx.circuit_size)
           * std::log(2.0 / tol.delta)
           / (tol.epsilon * tol.epsilon);
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    unsigned long samples = monte_carlo_samples(parse_method_args(ctx.args));
    double r = ctx.c.monteCarlo(ctx.gate, static_cast<unsigned>(samples));
    ctx.actual_method = "monte-carlo";
    return r;
  }
};

/// Karp-Luby FPRAS over a DNF-shaped monotone circuit.  Relative portfolio member
/// (chosen on DNFs the cheap exact methods do not resolve) and by-name; runs before
/// the multivalued rewrite (it rejects multivalued inputs anyway).
class KarpLubyMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "karp-luby"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Relative; }
  bool inDefaultChain() const override { return true; }
  bool isDeterministic() const override { return false; } // (eps,delta) sampler
  // Cost / applicability need the DNF-shape feature; the chooser acquires it
  // before calling them.
  std::vector<Feature> requiredFeatures(const Tolerance &) const override {
    return {Feature::DnfShape};
  }
  bool applicable(const EvalContext &ctx, const Tolerance &) const override {
    return ctx.dnf_ok_;
  }
  // O(S*m / eps^2 * ln(1/delta)) -- relative, p-independent (the m clauses
  // replace the 1/p of plain MC).
  double estimatedCost(const EvalContext &ctx, const Tolerance &tol) const override {
    if(tol.epsilon <= 0.) return std::numeric_limits<double>::infinity();
    const double m = static_cast<double>(ctx.dnf_num_clauses_ > 0
                                         ? ctx.dnf_num_clauses_ : 1);
    return kCostKarpLuby * static_cast<double>(ctx.circuit_size) * m
           * std::log(2.0 / tol.delta)
           / (tol.epsilon * tol.epsilon);
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    std::vector<gate_t> clauses;
    std::vector<std::set<gate_t> > supports;
    if(!ctx.c.dnfShape(ctx.gate, clauses, supports)) {
      provsql_warning("method 'karp-luby' applies only to a DNF-shaped circuit "
                      "(a monotone OR-of-ANDs over input leaves); negation, "
                      "comparison, aggregation, random-variable and "
                      "multivalued-input gates are not supported");
      provsql_error("method 'karp-luby' requires a DNF-shaped provenance "
                    "circuit");
    }
    double r = evaluate_karp_luby(ctx.c, clauses, supports,
                                  parse_method_args(ctx.args));
    ctx.actual_method = "karp-luby";
    return r;
  }
};

/// Whole-circuit (eps,delta)-RELATIVE estimate via the Dagum-Karp-Luby-Ross stopping
/// rule -- the universal relative fallback (plain Boolean / RV / HAVING agg alike).
/// Relative portfolio member and by-name ('stopping-rule').  Operates on the
/// GenericCircuit (ctx.gc / ctx.gc_root), so it applies to every circuit regardless
/// of whether the Boolean view built; delegates to run_stopping_rule for the
/// max_samples cap, the relative->additive degradation, and the guarantee NOTICE.
class StoppingRuleMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "stopping-rule"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Relative; }
  bool inDefaultChain() const override { return true; }
  bool isDeterministic() const override { return false; } // (eps,delta) sampler
  // O(S / (p*eps^2) * ln(1/delta)); p is not a static feature, modelled
  // optimistically at p ~ 1 (see the kCost block).  Above karp-luby on DNFs and
  // above plain MC, but below the cheap exact methods so "exact when cheaper" wins.
  double estimatedCost(const EvalContext &ctx, const Tolerance &tol) const override {
    if(tol.epsilon <= 0.) return std::numeric_limits<double>::infinity();
    const double budget = std::log(2.0 / tol.delta)
                          / (tol.epsilon * tol.epsilon);
    const double upper = kCostStoppingRule
                         * static_cast<double>(ctx.circuit_size) * budget;
    // Too few successes say little of p, which can be arbitrarily small.
    if(ctx.pilot.successes < kPilotMinSuccesses)
      return upper;
    const double p = static_cast<double>(ctx.pilot.successes)
                     / ctx.pilot.samples;
    // The rule draws about 4 (e-2) (1+eps) ln(2/delta) / eps^2 / p worlds.
    const double expected = kCostSamplingVisit * ctx.pilot.visits
                            * 4. * (std::exp(1.) - 2.) * (1. + tol.epsilon)
                            * budget / p;
    return std::min(upper, std::max(kCostSamplingFloor, expected));
  }
  // On the additive path, monte-carlo is always cheaper: no need of a pilot.
  std::vector<Feature> requiredFeatures(const Tolerance &tol) const override {
    if(tol.kind == ToleranceKind::Relative && tol.epsilon > 0.)
      return {Feature::SamplingPilot};
    return {};
  }
  // Samples the generic circuit, blocks included: no need of the rewrite.
  bool handlesMultivalued() const override { return true; }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    double r = 0.;
    run_stopping_rule(*ctx.gc, ctx.gc_root, parse_method_args(ctx.args), r,
                      ctx.actual_method);
    return r;
  }
};

/// Exact inclusion-exclusion over a monotone DNF.  Portfolio member (runs before
/// the multivalued rewrite, like karp-luby; dnfShape rejects multivalued inputs)
/// and by-name.  Work-weighted cost N*2^m in the clause count m: the chooser
/// picks it over possible-worlds when there are fewer clauses than inputs
/// (m < N), and over the compilers when m is small -- yet it stays behind
/// linear-exact 'independent' on a read-once DNF.
class SieveMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "sieve"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool inDefaultChain() const override { return true; }
  // Cost / applicability need the DNF-shape feature; the chooser acquires it
  // before calling them.
  std::vector<Feature> requiredFeatures(const Tolerance &) const override {
    return {Feature::DnfShape};
  }
  bool applicable(const EvalContext &ctx, const Tolerance &) const override {
    return ctx.dnf_ok_ && ctx.dnf_num_clauses_ <= kSieveSanityMaxClauses;
  }
  // O(S * 2^m): inclusion-exclusion over 2^m clause subsets, each a product over
  // the union of supports (bounded by the circuit).
  double estimatedCost(const EvalContext &ctx, const Tolerance &) const override {
    if(!ctx.dnf_ok_)
      return std::numeric_limits<double>::infinity();
    return kCostSieve * static_cast<double>(ctx.circuit_size)
           * pow2_clamped(ctx.dnf_num_clauses_);
  }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    // Auto-chosen on a relative/additive path, the args are the path's (eps,delta)
    // tolerance, legitimately ignored by an exact method -- only warn when sieve was
    // requested explicitly.
    if(ctx.explicitly_named && !ctx.args.empty())
      provsql_warning("Argument '%s' ignored for method sieve",
                      ctx.args.c_str());
    // Build the full clauses + supports now (only paid because sieve was
    // chosen); the cheap feature only validated the shape and counted clauses.
    std::vector<gate_t> clauses;
    std::vector<std::set<gate_t> > supports;
    if(!ctx.c.dnfShape(ctx.gate, clauses, supports)) {
      provsql_warning("method 'sieve' applies only to a DNF-shaped circuit "
                      "(a monotone OR-of-ANDs over input leaves); negation, "
                      "comparison, aggregation, random-variable and "
                      "multivalued-input gates are not supported");
      provsql_error("method 'sieve' requires a DNF-shaped provenance circuit");
    }
    double r = ctx.c.sieve(clauses, supports);
    ctx.actual_method = "sieve";
    return r;
  }
};

/// d-tree: deterministic anytime interval bounds for a Boolean circuit (Olteanu-
/// Huang), with an optimised path for a monotone DNF.  Refines the cheap leaf
/// bound by independent-or decomposition and Shannon expansion until the tolerance
/// is met (exact when run to a zero-width interval), returning a certified
/// interval -- no failure probability.  In the default chain on every path, and
/// selectable by name.
class DTreeBoundsMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "d-tree"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Exact; }
  bool inDefaultChain() const override { return true; }
  // isDeterministic() defaults to true: the certified interval carries no
  // failure probability.  That is the d-tree's reason for being in the chain --
  // it is the ONLY non-exact method admissible for a delta == 0 request, and its
  // cost is delta-INDEPENDENT, so it overtakes the (eps,delta) samplers as delta
  // shrinks.  On low treewidth the exact compilers still win on cost; the d-tree
  // is auto-selected for deterministic / low-delta approximation and for exact
  // where the treewidth exceeds tree-decomposition's cap.
  std::vector<Feature> requiredFeatures(const Tolerance &) const override {
    // DnfShape selects the optimised monotone-DNF clause path and supplies the
    // clause count for the exact cost; a non-DNF circuit uses the general
    // circuit recursion (dtreeBoundsCircuit), so the method is applicable either
    // way -- the feature is a hint, not a gate.
    return {Feature::DnfShape};
  }
  bool applicable(const EvalContext &, const Tolerance &) const override {
    // Applies to any Boolean circuit.
    return true;
  }
  // A multivalued block is expanded at once, one branch per alternative.  The
  // rewrite to independent Booleans would hide a DNF behind negations, and
  // need several expansions to settle a block.
  bool handlesMultivalued() const override { return true; }
  double estimatedCost(const EvalContext &ctx, const Tolerance &tol) const override {
    const double S = static_cast<double>(ctx.circuit_size);
    // Approximate (DNF or general circuit): the anytime early stop caps the work
    // (and it is delta-independent); grows as eps tightens.  This is the d-tree's
    // edge on a non-DNF circuit -- it returns certified bounds where the exact
    // compilers would do full work.  NB the treewidth proxy is NOT used -- it
    // mispredicts this engine (cliques collapse fast under Shannon + subsumption,
    // low-w cycles do not).
    if(tol.kind != ToleranceKind::Exact && tol.epsilon > 0.) {
      // The general (non-DNF) path first computes every gate's footprint.
      const double footprint = ctx.dnf_multivalued_ok_ ? 0.
        : kCostDTreeFootprint * S * static_cast<double>(ctx.n_inputs);
      return std::max(ctx.dtree_cost_floor_,
                      kCostDTreeApprox * S / tol.epsilon + footprint);
    }
    // Exact: memoised Shannon compilation, ~S*m.  Pessimistic vs tree-
    // decomposition (tighter constant) on low treewidth, so it is picked for
    // exact only where tree-decomposition bails (treewidth above its cap).  Only
    // the monotone-DNF fast path competes for exact auto-selection.  The running
    // time of the general recursion on a non-DNF circuit cannot be predicted: an
    // infinite cost makes it the last resort, tried once every other method
    // (possible-worlds / tree-decomposition / compilation) has been ruled out.
    if(!ctx.dnf_multivalued_ok_)
      return std::numeric_limits<double>::infinity();
    const double m = static_cast<double>(ctx.dnf_num_clauses_ > 0
                                         ? ctx.dnf_num_clauses_ : 1);
    return std::max(ctx.dtree_cost_floor_, kCostDTreeExact * S * m);
  }
  double evaluate(EvalContext &ctx, const Tolerance &tol) const override {
    // Monotone-DNF circuits take the optimised clause path; everything else
    // (negation / EXCEPT, nested AND/OR, arbitrary sharing) takes the general
    // circuit recursion.  Both are the same Olteanu-Huang-Koch anytime engine.
    std::vector<gate_t> clause_roots;
    std::vector<std::set<gate_t> > supports;
    const BooleanCircuit &c = ctx.nativeCircuit();
    const bool is_dnf = c.dnfShape(ctx.gate, clause_roots, supports, true);
    ctx.actual_method = "d-tree";

    // Effective tolerance: a relative/additive PATH supplies it via `tol`; an
    // explicit by-name 'd-tree' is exact, unless an epsilon arg is given, which
    // is read as an additive (default) or relative accuracy, following kind.
    // delta is checked but unused: the interval holds with certainty.
    ToleranceKind kind = tol.kind;
    double eps = tol.epsilon;
    if(ctx.explicitly_named) {
      MethodArgs a = parse_method_args(ctx.args);
      reject_unknown_keys(a, {"epsilon", "delta", "kind"}, "d-tree");
      if(!a.positional.empty())
        provsql_error("method 'd-tree': unexpected argument '%s'",
                      a.positional[0].c_str());
      if(!a.has("epsilon") && (a.has("kind") || a.has("delta")))
        provsql_error("method 'd-tree': %s requires epsilon",
                      a.has("kind") ? "kind" : "delta");
      if(a.has("epsilon")) {
        double unused_delta = 0.;
        parse_eps_delta(a, "d-tree", eps, unused_delta);
        const std::string k = a.has("kind") ? a.get("kind") : "additive";
        if(k == "additive")
          kind = ToleranceKind::Additive;
        else if(k == "relative")
          kind = ToleranceKind::Relative;
        else
          provsql_error("method 'd-tree': kind must be 'additive' or "
                        "'relative', not '%s'", k.c_str());
      }
    }

    // Tolerance -> absolute interval-width target for the recursion.
    double max_width;
    if(kind == ToleranceKind::Additive && eps > 0.) {
      // Additive eps: half-width <= eps means |est - p| <= eps.
      max_width = 2. * eps;
    } else if(kind == ToleranceKind::Relative && eps > 0.) {
      // Relative eps: with p >= L (the cheap lower bound), a half-width <=
      // eps*L gives |est - p| <= eps*L <= eps*p.  The cheap lower bound is
      // dnfBounds on the DNF path; on the general path it is the leaf bound the
      // recursion returns for a trivially-wide target.
      double l0;
      if(is_dnf) {
        double u0;
        c.dnfBounds(supports, l0, u0);
      } else {
        l0 = provsql::dtreeBoundsCircuit(c, ctx.gate, 1.0).lower;
      }
      max_width = 2. * eps * l0;
    } else {
      max_width = 0.; // exact
    }

    // Speculative-execution budget: convert the chooser's ms budget (the
    // next-best method's cost) into a subproblem cap, so the d-tree bails (throws,
    // chooser re-ranks it) rather than blowing up on a high-treewidth circuit its
    // cheap-feature cost estimate mis-rated.  An explicit by-name call runs
    // unbounded (it is the user's deliberate choice, with no chooser fallback);
    // the debug GUC provsql.dtree_max_subproblems imposes an extra hard cap.
    unsigned long budget_steps = 0; // 0 = unbounded
    if(!ctx.explicitly_named && std::isfinite(ctx.cost_budget)) {
      const double ms_per_step = is_dnf ? kCostDTreeMsPerStepDnf
                                        : kCostDTreeMsPerStepGeneral;
      budget_steps = static_cast<unsigned long>(
        std::max(1.0, ctx.cost_budget / ms_per_step));
    }
    if(provsql_dtree_max_subproblems > 0) {
      unsigned long cap = static_cast<unsigned long>(provsql_dtree_max_subproblems);
      budget_steps = (budget_steps == 0) ? cap : std::min(budget_steps, cap);
    }

    // Wall-clock backstop: ten times the budget, for a circuit whose
    // subproblems cost far more than the per-step calibration (heavy sharing,
    // as in a recursion's Boolean expansion).  It never binds where the
    // calibration holds, so the step budget keeps the choice deterministic.
    double budget_ms = 0.;
    if(!ctx.explicitly_named && std::isfinite(ctx.cost_budget))
      budget_ms = std::max(50., 10. * ctx.cost_budget);

    unsigned long steps = 0;
    provsql::DTreeInterval iv;
    try {
      iv = is_dnf
        ? provsql::dtreeBounds(c, std::move(supports), max_width, budget_steps,
                               &steps, budget_ms)
        : provsql::dtreeBoundsCircuit(c, ctx.gate, max_width, budget_steps,
                                      &steps, budget_ms);
    } catch(MemoryLimitExceeded &) {
      // More time would not help: drop out.
      throw;
    } catch(CircuitException &e) {
      // Overran the budget: compete again at twice that, so the work wasted on
      // this method stays within a constant factor of what it finally spends.
      if(ctx.explicitly_named || !std::isfinite(ctx.cost_budget)
         || provsql_interrupted)
        throw;
      ctx.dtree_cost_floor_ = 2. * ctx.cost_budget;
      throw MethodRepricedException(e.what());
    }
    if(provsql_verbose >= 50)
      provsql_notice("calibrate kind=dtree path=%s S=%zu N=%zu steps=%lu budget=%lu",
                     is_dnf ? "dnf" : "circuit", ctx.circuit_size, ctx.n_inputs,
                     steps, budget_steps);
    const double est = 0.5 * (iv.lower + iv.upper);

    // Deterministic certificate (delta = 0) whenever an approximation was
    // actually returned (the interval did not collapse to a point).
    if(iv.upper > iv.lower) {
      const double half = 0.5 * (iv.upper - iv.lower);
      if(kind == ToleranceKind::Relative && est > 0.)
        emit_guarantee("relative", half / est, 0., 0, -1, nullptr);
      else
        emit_guarantee("additive", half, 0., 0, -1, nullptr);
    }
    return est;
  }
};

/// weightmc: backward-compatible alias for the weighted-model-counter path.
class WeightmcMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "weightmc"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Relative; }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    std::string opt = wmc_opt_from_args(parse_method_args(ctx.args), "weightmc");
    emit_guarantee("relative", eps_from_wmc_opt(opt), -1., 0, -1, "weightmc");
    double r = ctx.c.wmcCount(ctx.gate, "weightmc", opt);
    ctx.actual_method = "weightmc";
    return r;
  }
};

/// wmc: any registered weighted model counter, selected by tool=<name>.
class WmcMethod : public ProbabilityMethod {
public:
  std::string name() const override { return "wmc"; }
  ToleranceKind guaranteeKind() const override { return ToleranceKind::Relative; }
  double evaluate(EvalContext &ctx, const Tolerance &) const override {
    MethodArgs a = parse_method_args(ctx.args);
    std::string tool, tool_args;
    if(a.has("tool") || a.has("epsilon") || a.has("delta")) {
      reject_unknown_keys(a, {"tool", "epsilon", "delta"}, "wmc");
      tool = a.get("tool");
      if(tool.empty() && !a.positional.empty())
        tool = a.positional[0];
      if(tool.empty())
        provsql_error("method 'wmc' requires a tool (tool=<name>)");
      if(a.has("epsilon") || a.has("delta")) {
        double eps = 0.8, delta = 0.5;  // validate ranges uniformly
        parse_eps_delta(a, "wmc", eps, delta);
        tool_args = a.get("delta") + ";" + a.get("epsilon");
      }
    } else {
      auto sep = ctx.args.find(';');
      tool = (sep == std::string::npos) ? ctx.args : ctx.args.substr(0, sep);
      tool_args = (sep == std::string::npos) ? std::string()
                                             : ctx.args.substr(sep + 1);
    }
    if(is_approx_wmc_tool(tool))
      emit_guarantee("relative", eps_from_wmc_opt(tool_args), -1., 0, -1,
                     tool.c_str());
    double r = ctx.c.wmcCount(ctx.gate, tool, tool_args);
    // Report WHICH counter ran (e.g. "wmc:ganak"), mirroring "compilation:d4".
    ctx.actual_method = tool.empty() ? "wmc" : "wmc:" + tool;
    return r;
  }
};

}  // anonymous namespace

void MethodCatalog::registerMethod(std::unique_ptr<ProbabilityMethod> m)
{
  methods_.push_back(std::move(m));
}

// Base implementation: only the producesDD() methods override this.
dDNNF ProbabilityMethod::buildDD(EvalContext &) const
{
  throw CircuitException("method '" + name()
                         + "' does not construct a d-DNNF");
}

dDNNF makeDDAuto(BooleanCircuit &c, gate_t g)
{
  // The d-D portfolio reads only the Boolean view, so the generic-circuit
  // pointers are null (never dereferenced by interpret-as-dd /
  // tree-decomposition / compilation) and the request is the exact path.
  std::string no_args;
  EvalContext ctx{/*gc=*/nullptr, /*gc_root=*/gate_t{}, /*token=*/pg_uuid_t{},
                  c, g, /*gc_to_bc=*/nullptr, /*inv_free_cert=*/false, no_args,
                  /*explicitly_named=*/false,
                  /*n_inputs=*/c.getNbInputsAfterRewrite(),
                  /*circuit_size=*/c.getNbGates()};
  return MethodCatalog::instance().chooseAndBuildDD(ctx, Tolerance{});
}

const ProbabilityMethod *MethodCatalog::byName(const std::string &n) const
{
  for(const auto &m : methods_)
    if(m->name() == n)
      return m.get();
  return nullptr;
}

/// Admissibility of a method's guarantee under a requested tolerance.  The paths
/// nest Exact ⊂ Relative ⊂ Additive: a method is admissible iff its guarantee is at
/// least as tight as the request (an exact method serves any path -- "exact when
/// cheaper"; a relative method serves relative & additive; an additive method serves
/// only additive).  This both widens the relative/additive portfolios to the
/// approximate members AND keeps the exact path (which calls chooseAndRun with an
/// Exact tolerance) from ever selecting an approximate method.
static bool toleranceAdmits(ToleranceKind request, ToleranceKind method)
{
  switch(request) {
  case ToleranceKind::Exact:    return method == ToleranceKind::Exact;
  case ToleranceKind::Relative: return method != ToleranceKind::Additive;
  case ToleranceKind::Additive: return true;
  }
  return false;
}

namespace {

/// Uniform-cost search shared by chooseAndRun (returns a probability) and
/// chooseAndBuildDD (returns a d-DNNF artifact).  @p run performs the chosen
/// method's work and returns the result of type @c R (calling @c evaluate or
/// @c buildDD respectively); everything else -- lazy feature acquisition, the
/// cheapest-first ranking, the speculative budget, and dropping a method that
/// throws -- is identical for both, so it lives here once.
template<class R, class Run, class Dropped>
R runPortfolio(EvalContext &ctx, const Tolerance &tol,
               std::vector<const ProbabilityMethod *> portfolio, Run run,
               Dropped dropped)
{
  // Each step either RUNS the cheapest ready method or ACQUIRES the cheapest
  // pending feature -- and we acquire a feature only when no ready method is
  // already cheaper than acquiring it (a feature-gated method then costs at
  // least that much anyway).  So a feature costing more than the cheapest ready
  // method is never computed: 'independent' resolves a read-once circuit without
  // the treewidth proxy, after the cheaper dnfShape walk.  A method that throws
  // when attempted is dropped (its implicit feature -- e.g. 'independent'
  // learning the circuit is not independent), unless it throws
  // MethodRepricedException, which keeps it at its new estimate; the last such
  // error propagates if the portfolio is exhausted.
  std::set<Feature> acquired;
  std::string last_error;
  bool have_last_error = false;

  while(true) {
    // The cheapest ready (all required features acquired) and applicable method,
    // and the set of features still gating the not-ready ones.
    const ProbabilityMethod *best = nullptr;
    double best_cost = std::numeric_limits<double>::infinity();
    double second_cost = std::numeric_limits<double>::infinity();
    std::set<Feature> pending;
    for(const ProbabilityMethod *m : portfolio) {
      bool ready = true;
      for(Feature f : m->requiredFeatures(tol))
        if(acquired.find(f) == acquired.end()) { ready = false; pending.insert(f); }
      if(!ready || !m->applicable(ctx, tol))
        continue;
      double cost = m->estimatedCost(ctx, tol);
      // An infinite cost marks a method of last resort: it is eligible, but
      // only wins once no method of finite cost is left, and it never bounds
      // the budget of another one.  Sampling, where the caller can fall back
      // to it, is preferred.
      if(ctx.sampling_fallback && !std::isfinite(cost))
        continue;
      if(best == nullptr || cost < best_cost) {
        second_cost = best_cost; best_cost = cost; best = m;
      }
      else if(cost < second_cost) { second_cost = cost; }
    }
    // Speculative-execution budget: bound the chosen method's work at the cost of
    // the next-cheapest ready alternative (infinity if it is the only one).  A
    // budget-aware method (the d-tree) bails past this and the catch below drops
    // it to that alternative, so wasted work is at most ~the safe fallback's cost.
    ctx.cost_budget = second_cost;

    // The cheapest feature we could acquire to reveal more method costs.
    bool have_pending = false;
    Feature cheapest_f = Feature::DnfShape;
    double cheapest_fc = std::numeric_limits<double>::infinity();
    for(Feature f : pending) {
      double fc = ctx.featureCost(f);
      if(fc < cheapest_fc) { cheapest_fc = fc; cheapest_f = f; have_pending = true; }
    }

    // An evaluation outside the Boolean view is cheaper than anything left to
    // do here: leave it to the caller.
    if(std::min(best != nullptr ? best_cost
                                : std::numeric_limits<double>::infinity(),
                have_pending ? cheapest_fc
                             : std::numeric_limits<double>::infinity())
       > ctx.outside_cost)
      throw CircuitException(
        "an evaluation outside the Boolean circuit is cheaper");

    if(best != nullptr && (!have_pending || best_cost <= cheapest_fc)) {
      // Run the cheapest method: nothing cheaper could be revealed by acquiring
      // a feature first.  A Boolean-only method (handlesMultivalued() == false)
      // gets multivalued / BID blocks rewritten to independent Booleans first;
      // booleanSubcircuitProbability applies the same rule to a named method
      // (idempotent, and a no-op on a circuit with no mulinput gates).
      if(!best->handlesMultivalued())
        ctx.ensureMultivaluedRewritten();
      try {
        // Calibration (provsql.verbose_level >= 50): emit the raw cost parameters
        // and elapsed ms so each kCost can be fit so that cost ~ ms.
        if(provsql_verbose >= 50) {
          auto t0 = std::chrono::steady_clock::now();
          R r = run(best);
          provsql_limit_clear();
          double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
          provsql_notice("calibrate kind=method which=%s S=%zu N=%zu m=%zu w=%u "
                         "D=%u cost=%g ms=%g", best->name().c_str(),
                         ctx.circuit_size, ctx.n_inputs, ctx.dnf_num_clauses_,
                         ctx.tw_proxy_, ctx.tw_max_degree_, best_cost, ms);
          return r;
        }
        R r = run(best);
        // A method tried earlier may have stopped at a resource limit; this one
        // answered within it.
        provsql_limit_clear();
        return r;
      } catch(MethodRepricedException &e) {
        if(provsql_interrupted)
          throw;
        if(provsql_verbose >= 50)
          provsql_notice("calibrate kind=repriced which=%s S=%zu cost=%g "
                         "budget=%g newcost=%g why=%s", best->name().c_str(),
                         ctx.circuit_size, best_cost, second_cost,
                         best->estimatedCost(ctx, tol), e.what());
        // The method stays in the running, so this is not its verdict: keep what
        // a dropped method reported, e.g., that no knowledge compiler is
        // installed, which is what the user can act on.
        if(!have_last_error) {
          last_error = e.what();
          have_last_error = true;
        }
      } catch(CircuitException &e) {
        if(provsql_interrupted)
          throw;  // a cancel / timeout -- do not silently try another method
        if(provsql_verbose >= 50)
          provsql_notice("calibrate kind=dropped which=%s S=%zu cost=%g "
                         "budget=%g why=%s", best->name().c_str(),
                         ctx.circuit_size, best_cost, second_cost, e.what());
        last_error = e.what();
        have_last_error = true;
        portfolio.erase(std::remove(portfolio.begin(), portfolio.end(), best),
                        portfolio.end());
        if(std::optional<R> r = dropped(best))
          return std::move(*r);
      }
    } else if(have_pending) {
      if(provsql_verbose >= 50) {
        auto t0 = std::chrono::steady_clock::now();
        ctx.acquireFeature(cheapest_f);
        double ms = std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - t0).count();
        provsql_notice("calibrate kind=feature which=%s S=%zu cost=%g ms=%g",
                       cheapest_f == Feature::DnfShape ? "DnfShape"
                       : cheapest_f == Feature::TreewidthProxy ? "TreewidthProxy"
                       : "SamplingPilot",
                       ctx.circuit_size, cheapest_fc, ms);
      } else {
        ctx.acquireFeature(cheapest_f);
      }
      acquired.insert(cheapest_f);
    } else {
      // No ready method and nothing left to acquire: the portfolio is exhausted.
      if(have_last_error)
        throw CircuitException(last_error);
      throw CircuitException("no applicable probability method in the portfolio");
    }
  }
}

}  // anonymous namespace

double MethodCatalog::chooseAndRun(EvalContext &ctx, const Tolerance &tol) const
{
  std::vector<const ProbabilityMethod *> portfolio;
  for(const auto &m : methods_)
    if(m->inDefaultChain() && toleranceAdmits(tol.kind, m->guaranteeKind())
       // A delta == 0 ("deterministic") request admits only deterministic
       // methods: the (eps,delta) samplers cannot honour delta = 0 (their cost
       // model even masks this by falling back to a finite delta), so they must
       // be excluded by admissibility, not left to lose on cost.
       && (tol.delta > 0. || m->isDeterministic()))
      portfolio.push_back(m.get());

  const auto keep = [](const ProbabilityMethod *) {
    return std::optional<double>();
  };
  const bool may_fold = evalOptActive(provsql_idp_fold, ctx)
                        && tol.kind == ToleranceKind::Exact
                        && !ctx.fold_component && !ctx.inv_free_cert
                        && !std::isfinite(ctx.outside_cost)
                        && rootRoute(ctx.gc, ctx.gc_root) == PROVSQL_ROUTE_NONE;
  if(!may_fold)
    return runPortfolio<double>(ctx, tol, std::move(portfolio),
      [&](const ProbabilityMethod *m){ return m->evaluate(ctx, tol); }, keep);

  const std::vector<const ProbabilityMethod *> all = portfolio;
  const auto fold = [&](const ProbabilityMethod *failed)
                    -> std::optional<double> {
    if(failed->name() != "independent")
      return std::nullopt;
    const BooleanGate type = ctx.c.getGateType(ctx.gate);
    if(type != BooleanGate::AND && type != BooleanGate::OR)
      return std::nullopt;
    if(!probCacheEligible(ctx.c, ctx.gate))
      return std::nullopt;

    // Thrown where the root has nothing to fold: one group of children
    // sharing inputs.
    struct NothingToFold {};

    std::vector<std::string> used;
    ProbFoldEval eval;
    eval.part = [&](BooleanCircuit &part, gate_t part_root, bool linked) {
      EvalContext sub{nullptr, gate_t{}, pg_uuid_t{}, part, part_root, nullptr,
                      false, ctx.args, false, part.getInputs().size(),
                      part.getNbGates()};
      sub.linked_group = linked;
      sub.fold_component = true;
      sub.sampling_fallback = ctx.sampling_fallback;
      const double p = runPortfolio<double>(sub, tol, all,
        [&](const ProbabilityMethod *m){ return m->evaluate(sub, tol); },
        keep);
      if(std::find(used.begin(), used.end(), sub.actual_method) == used.end())
        used.push_back(sub.actual_method);
      return p;
    };
    eval.whole = []() -> double { throw NothingToFold(); };
    try {
      const double r = probFoldedProbability(ctx.c, ctx.gate, eval);
      std::string name = "fold";
      for(const std::string &u : used)
        if(!u.empty())
          name += "," + u;
      ctx.actual_method = name;
      return r;
    } catch(NothingToFold &) {
      // The portfolio this is called from goes on with the remaining methods
      // on the whole circuit.  Running them here would run them twice when
      // they all fail, the caller trying them again after us.
    } catch(CircuitException &) {
      if(provsql_interrupted)
        throw;
      // A part resisted every method: the caller tries the whole circuit.
    }
    // Either way the root is not folded again by the methods that follow,
    // which would only split it into the same groups.
    ctx.fold_component = true;
    return std::nullopt;
  };
  return runPortfolio<double>(ctx, tol, std::move(portfolio),
    [&](const ProbabilityMethod *m){ return m->evaluate(ctx, tol); }, fold);
}

dDNNF MethodCatalog::chooseAndBuildDD(EvalContext &ctx, const Tolerance &tol) const
{
  // The d-D portfolio is the producesDD() methods (interpret-as-dd /
  // tree-decomposition / compilation): all exact, so no tolerance filtering.
  // interpret-as-dd is by-name-only for the probability chain (independent
  // subsumes it there) but IS the cheapest artifact route here, so it is
  // included via producesDD(), not inDefaultChain().
  std::vector<const ProbabilityMethod *> portfolio;
  for(const auto &m : methods_)
    if(m->producesDD())
      portfolio.push_back(m.get());
  return runPortfolio<dDNNF>(ctx, tol, std::move(portfolio),
    [&](const ProbabilityMethod *m){ return m->buildDD(ctx); },
    [](const ProbabilityMethod *) { return std::optional<dDNNF>(); });
}

const MethodCatalog &MethodCatalog::instance()
{
  static const MethodCatalog cat = [] {
    MethodCatalog c;
    // Exact portfolio (registration order is irrelevant -- the chooser sorts by
    // estimatedCost): independent, inversion-free, possible-worlds (2^N),
    // tree-decomposition, compilation.  interpret-as-dd is NOT in the portfolio
    // -- it is redundant with independent (see InterpretAsDd).
    c.registerMethod(std::make_unique<IndependentMethod>());
    // The three planner-time routes: same sweep as 'independent', reported (and
    // invocable) under the name of the rewrite that produced the circuit.
    // Mutually exclusive with 'independent' and with each other via the root's
    // route tag, so the identical cost never has to be tie-broken.
    c.registerMethod(std::make_unique<RouteMethod>(
                       PROVSQL_ROUTE_SQ_REWRITE, "sq-rewrite",
                       "a provenance root produced by the safe-query "
                       "(read-once) rewriter"));
    c.registerMethod(std::make_unique<RouteMethod>(
                       PROVSQL_ROUTE_BOUNDED_JW, "bounded-jw",
                       "a provenance root produced by the joint-width UCQ "
                       "compiler"));
    c.registerMethod(std::make_unique<RouteMethod>(
                       PROVSQL_ROUTE_REACHABILITY, "reachability",
                       "a provenance root produced by the reachability "
                       "compiler"));
    c.registerMethod(std::make_unique<InversionFreeMethod>());
    c.registerMethod(std::make_unique<MobiusMethod>());
    c.registerMethod(std::make_unique<TreeDecompositionMethod>());
    c.registerMethod(std::make_unique<CompilationMethod>());
    c.registerMethod(std::make_unique<PossibleWorldsMethod>());
    c.registerMethod(std::make_unique<SieveMethod>());
    c.registerMethod(std::make_unique<DTreeBoundsMethod>());
    // Approximate portfolio members.  Admissibility (toleranceAdmits) keeps them out
    // of the exact path: monte-carlo (additive) serves only 'additive';
    // karp-luby / stopping-rule (relative) serve 'relative' and 'additive'.
    c.registerMethod(std::make_unique<MonteCarloMethod>());
    c.registerMethod(std::make_unique<KarpLubyMethod>());
    c.registerMethod(std::make_unique<StoppingRuleMethod>());
    // By-name-only methods (out of the auto-chooser): interpret-as-dd is redundant
    // with independent; weightmc / wmc are external subprocess counters needing a
    // tool argument, so they are not auto-spawned on a relative request.
    c.registerMethod(std::make_unique<InterpretAsDdMethod>());
    c.registerMethod(std::make_unique<WeightmcMethod>());
    c.registerMethod(std::make_unique<WmcMethod>());
    return c;
  }();
  return cat;
}

/// Size of a circuit with recursions on cyclic data, and of its Boolean
/// expansion: the gates reachable from the root, plus, for each cyclic
/// component of k rows of an equation system, the 2 * (k-1) * terms gates of
/// the rounds the BoolExpr translation unrolls it into.
struct ExpansionEstimate {
  double circuit_gates = 0.;  ///< Gates reachable from the root
  double expanded_gates = 0.; ///< Gates of the Boolean expansion
};

static ExpansionEstimate estimateBooleanExpansion(const GenericCircuit &gc,
                                                  gate_t root)
{
  ExpansionEstimate e;
  std::unordered_set<gate_t> seen;
  std::vector<gate_t> stack{root};
  while(!stack.empty()) {
    const gate_t g = stack.back();
    stack.pop_back();
    if(!seen.insert(g).second)
      continue;
    e.circuit_gates += 1.;
    if(gc.getGateType(g) == gate_fixsystem) {
      const FixSystemLinear l = gc.linearizeFixSystem(g);
      std::vector<std::vector<std::size_t> > adj(l.n);
      for(std::size_t j = 0; j < l.n; ++j)
        for(const auto &t : l.out[j])
          adj[j].push_back(t.first);
      std::vector<std::size_t> comp_of(l.n);
      const auto comps = fixSystemComponents(adj);
      for(std::size_t c = 0; c < comps.size(); ++c)
        for(const auto v : comps[c])
          comp_of[v] = c;
      for(std::size_t c = 0; c < comps.size(); ++c) {
        if(comps[c].size() < 2)
          continue;
        double terms = 0.;
        for(const auto i : comps[c])
          for(const auto &t : l.in[i])
            if(comp_of[t.first] == c)
              terms += 1.;
        e.expanded_gates +=
          2. * static_cast<double>(comps[c].size() - 1) * terms;
      }
    }
    for(gate_t c : gc.getWires(g))
      stack.push_back(c);
  }
  e.expanded_gates += e.circuit_gates;
  return e;
}

double booleanSubcircuitProbability(GenericCircuit &gc, gate_t root,
                                    const std::string &method,
                                    const std::string &args,
                                    bool inv_free_cert, const Tolerance &tol,
                                    bool mc_fallback,
                                    std::string *actual_method_out)
{
  const pg_uuid_t token = string2uuid(gc.getUUID(root));
  const bool is_path =
    method.empty() || method == "default" || method == "exact";

  /* A recursion on cyclic data: its Boolean view expands every cyclic
   * component into rounds, which can be far larger than the circuit.  An
   * approximation samples the equation systems directly when that is cheaper
   * than building the expansion (or when it would not fit); an exact answer
   * needs the expansion, and is refused when it would not fit. */
  bool skip_boolean_view = false;
  double outside_cost = std::numeric_limits<double>::infinity();
  if(circuitHasFixpoint(gc, root)) {
    const ExpansionEstimate e = estimateBooleanExpansion(gc, root);
    const bool too_large = e.expanded_gates > kMaxBooleanExpansion;
    if(tol.kind != ToleranceKind::Exact && tol.delta > 0.
       && tol.epsilon > 0.) {
      const double per_sample = tol.kind == ToleranceKind::Additive
                                  ? kCostMonteCarlo : kCostStoppingRule;
      const double sampling = per_sample * e.circuit_gates
                              * std::log(2.0 / tol.delta)
                              / (tol.epsilon * tol.epsilon);
      skip_boolean_view =
        too_large || kCostBooleanExpansion * e.expanded_gates >= sampling;
      // Once built, the Boolean view's methods compete with the sampling.
      outside_cost = sampling;
    } else if(too_large) {
      if(mc_fallback)
        skip_boolean_view = true;
      else
        throw CircuitRefusal(
          PROVSQL_GAP, "recursion-expansion-too-large",
          "the Boolean circuit of this recursion on cyclic data would have "
          "about " + std::to_string(static_cast<long long>(e.expanded_gates))
          + " gates, too many to build "
          "for an exact probability; ask for an approximation instead "
          "('additive' or 'relative', or 'monte-carlo'), which solves the "
          "recursion in each sampled world");
    }
  }

  // Boolean-view portfolio.  Skip the build when the circuit carries random
  // variables (the BoolExpr translation drops gate_rv and rejects an RV
  // gate_cmp), or when a large sampleable HAVING aggregate under an
  // approximate request would force provsql_having's non-terminating
  // threshold-lineage expansion -- those go straight to the estimators below.
  const bool sampleable_agg = circuitHasUnresolvedSampleableAgg(gc, root);
  /* A contribution that is itself an aggregate result has no Boolean view at
   * all (its value is one per world, not a gate_value the translation can
   * read), so such a circuit goes straight to the estimators below rather than
   * meeting the semiring as an unresolved comparison. */
  const bool nested_agg = circuitHasNestedAggValue(gc, root);
  if (!skip_boolean_view && !circuitHasRV(gc, root) && !nested_agg &&
      !(sampleable_agg && tol.delta > 0.)) {
    try {
      gate_t gate;
      std::unordered_map<gate_t, gate_t> gc_to_bc;
      BooleanCircuit c = getBooleanCircuit(gc, token, gate, gc_to_bc);
      EvalContext ctx{&gc, root, token, c, gate, &gc_to_bc,
                      inv_free_cert, args, /*explicitly_named=*/!is_path,
                      /*n_inputs=*/c.getNbInputsAfterRewrite(),
                      /*circuit_size=*/c.getNbGates()};
      ctx.outside_cost = outside_cost;
      ctx.sampling_fallback = tol.kind == ToleranceKind::Exact && mc_fallback
                              && provsql_rv_mc_samples > 0;
      double result;
      if (is_path) {
        // The empty / "default" / "exact" method runs the cost-ordered
        // auto-chooser under the requested tolerance.
        result = MethodCatalog::instance().chooseAndRun(ctx, tol);
      } else {
        const ProbabilityMethod *m = MethodCatalog::instance().byName(method);
        if (m == nullptr)
          provsql_error("Wrong method '%s' for probability evaluation",
                        method.c_str());
        // A Boolean-only method named explicitly gets multivalued / BID
        // blocks rewritten first (same rule as runPortfolio).
        if (!m->handlesMultivalued())
          ctx.ensureMultivaluedRewritten();
        result = m->evaluate(ctx, tol);
      }
      if (actual_method_out != nullptr)
        *actual_method_out = ctx.actual_method;
      return result;
    } catch (const semiring::SemiringException &) {
      // Boolean translation met a raw RV comparator: fall to the estimators.
      if (tol.kind == ToleranceKind::Exact && !mc_fallback) throw;
    } catch (const CircuitException &) {
      // Portfolio exhausted / Boolean view unbuildable: estimators or raise.
      // An exact value that provsql.max_memory did not leave room for is not
      // replaced with an estimate: raising the limit would give it.
      if (tol.kind == ToleranceKind::Exact
          && (!mc_fallback || provsql_memory_limit_pending())) throw;
    }
  }

  // No Boolean view: the tolerance-appropriate generic-circuit estimator.
  if (tol.delta == 0. && tol.kind != ToleranceKind::Exact)
    provsql_error(
      "a deterministic (delta = 0) guarantee is not available for this "
      "circuit: it carries random-variable or HAVING-aggregate gates, for "
      "which only the (eps,delta) samplers apply -- use delta > 0");
  if (tol.kind == ToleranceKind::Relative) {
    double result;
    std::string am;
    run_stopping_rule(gc, root, parse_method_args(args), result, am);
    if (actual_method_out != nullptr) *actual_method_out = am;
    return result;
  }
  if (tol.kind == ToleranceKind::Additive) {
    if (actual_method_out != nullptr) *actual_method_out = "monte-carlo";
    return monteCarloRV(
      gc, root, static_cast<int>(monte_carlo_samples(parse_method_args(args))));
  }
  // Exact request with no Boolean view: the moment path's fixed-sample MC
  // over the base RVs (mc_fallback).  probability_evaluate's exact arm routes
  // its RV circuits to monte-carlo upstream and passes mc_fallback = false,
  // so it raises here rather than silently sampling.
  if (!mc_fallback || provsql_rv_mc_samples <= 0)
    throw CircuitException(
      "booleanSubcircuitProbability: a random-variable comparator could not "
      "be resolved to a Boolean and no Monte Carlo fallback is available "
      "(provsql.rv_mc_samples = 0)");
  if (actual_method_out != nullptr) *actual_method_out = "monte-carlo";
  return monteCarloRV(gc, root, static_cast<int>(provsql_rv_mc_samples));
}

}  // namespace provsql

// ---------------------------------------------------------------------------
// Three-path tolerance surface (exact / relative / additive).
//
// The user grants a tolerance via the method name -- "exact" (alias for the
// empty/default method), "relative" (a (1±eps) guarantee), "additive"
// (|p̂-p| <= eps) -- and the system picks the mechanism, rather than naming an
// algorithm (named methods stay available as the EXPLAIN-level escape hatch).
// Admissibility nests exact ⊂ relative ⊂ additive, so every path returns an
// EXACT value when one is cheaply available ("exact when cheaper"): an exact
// result satisfies any (eps,delta).
//
// The relative/additive estimators run on the GenericCircuit (RV-aware), so they
// live here rather than in the BooleanCircuit catalog; folding them in behind a
// lazy Boolean build is the clean follow-up.
// ---------------------------------------------------------------------------

/// Whole-circuit (eps,delta)-relative estimate via the stopping rule (shared by
/// the explicit 'stopping-rule' method and the 'relative' path's estimator).
///
/// Complexity O(S / (p * eps^2) * ln(1/delta)): the Dagum rule draws ~Y1/p
/// whole-circuit worlds, each an O(S) evalBool.  The 1/p factor makes the cost
/// NOT a priori computable from static features -- a precise cost needs a
/// p-lower-bound feature -- which is why this estimator stays a path fallback
/// rather than a cost-ranked portfolio member for now.
static void run_stopping_rule(GenericCircuit &gc, gate_t gc_root,
                              const MethodArgs &a, double &result,
                              std::string &actual_method)
{
  SampleSpec s = parse_sample_spec(a, "stopping-rule");
  if(s.fixed)
    provsql_error("the relative / stopping-rule estimator is adaptive: give "
                  "epsilon=E[,delta=D][,max_samples=M], not a fixed sample "
                  "count");
  const unsigned long cap = s.has_max ? s.max_samples : 10000000UL;
  unsigned long used = 0;
  bool reached = false;
  result = provsql::monteCarloRVStopping(gc, gc_root, s.eps, s.delta, cap, used,
                                         reached);
  if(reached || used == 0) {
    emit_guarantee("relative", s.eps, s.delta, used, -1, "stopping-rule");
  } else {
    const double eps_add = sqrt(log(2.0 / 0.05) / (2.0 * used));
    provsql_warning("relative estimate: reached the %lu-sample cap before the "
                    "(epsilon=%g, delta=%g) relative target; reporting the "
                    "additive guarantee at the samples spent (the event is "
                    "likely rarer than this budget resolves -- raise "
                    "max_samples)", cap, s.eps, s.delta);
    emit_guarantee("additive", eps_add, 0.05, used, -1, "stopping-rule");
  }
  actual_method = "stopping-rule";
}

/// Record the method just used in the @c provsql.last_eval_method GUC
/// (comma-separated, deduplicated across calls in the session) so callers can
/// inspect which evaluation strategy the default auto-selection settled on.
/// Shared by the main dispatch and the early-returning gate_mobius route.
static void record_last_eval_method(const std::string &actual_method)
{
  if(actual_method.empty())
    return;
  std::string current = provsql_last_eval_method ? provsql_last_eval_method : "";
  bool changed = false;
  size_t start = 0;
  while(start <= actual_method.size()) {
    size_t end = actual_method.find(',', start);
    if(end == std::string::npos)
      end = actual_method.size();
    const std::string name = actual_method.substr(start, end - start);
    // Whole-name match: "tree-decomposition" is not already listed because
    // "cache:tree-decomposition" is.
    if(!name.empty()
       && ("," + current + ",").find("," + name + ",") == std::string::npos) {
      if(!current.empty()) current += ",";
      current += name;
      changed = true;
    }
    start = end + 1;
  }
  if(changed)
    SetConfigOption("provsql.last_eval_method", current.c_str(),
                    PGC_USERSET, PGC_S_SESSION);
}

/**
 * @brief Core implementation of probability evaluation for a circuit token.
 * @param token   UUID of the root provenance gate.
 * @param method  Evaluation method name (e.g. "independent", "monte-carlo").
 * @param args    Additional arguments for the chosen method.
 * @param isnull  Out-param set to @c true when the result is SQL NULL (a
 *                conditioned token whose evidence has probability zero); may
 *                be @c NULL when the caller does not need null-propagation.
 * @return        Float8 Datum containing the computed probability (undefined
 *                when @p isnull is set to @c true).
 */
/// Name of the exact route that enumerates the worlds of the inputs on the
/// circuit as it is, comparisons and aggregates evaluated per world.
static const char *const kPossibleWorldsAgg = "possible-worlds-aggregates";
/// Most inputs it enumerates the 2^n worlds of.
static const unsigned kPossibleWorldsAggMaxInputs = 20;

/// The most contributions an aggregation gate below @p root has, 0 when
/// neither a comparison nor an aggregation is there.  The worst case of the
/// Boolean view is the enumeration of the subsets of those contributions, so
/// this is what the enumeration of the worlds of the inputs competes with.
static unsigned maxAggContributions(const GenericCircuit &gc, gate_t root)
{
  std::unordered_set<gate_t> seen;
  std::stack<gate_t> todo;
  unsigned most = 0;
  bool any = false;
  todo.push(root);
  while(!todo.empty()) {
    gate_t g = todo.top();
    todo.pop();
    if(!seen.insert(g).second) continue;
    const gate_type t = gc.getGateType(g);
    if(t == gate_cmp || t == gate_agg) {
      any = true;
      if(t == gate_agg)
        most = std::max(most, static_cast<unsigned>(gc.getWires(g).size()));
    }
    for(gate_t c : gc.getWires(g)) todo.push(c);
  }
  return any ? std::max(most, 1u) : 0;
}

static Datum probability_evaluate_internal
  (pg_uuid_t token, const string &method, const string &args, bool *isnull)
{
  if(isnull != nullptr)
    *isnull = false;
  // Load the GenericCircuit once: we need it for the RV-detection
  // dispatch below, and getBooleanCircuit() reuses it internally so we
  // pay no extra cost compared to the previous flow.  Universal
  // cmp-resolution passes (RangeCheck) have already been applied
  // inside getGenericCircuit when the provsql.simplify_on_load GUC is
  // on (the default), so the circuit we receive here is already
  // peephole-pruned for any "always true / always false" comparator.
  GenericCircuit gc = getGenericCircuit(token);
  applyProbabilisticSimplification(gc);
  gate_t gc_root = gc.getGate(uuid2string(token));

  // Conditioning gate (the | / cond operator, uuid carrier): a terminal
  // gate_conditioned with children [target, evidence, joint], joint =
  // times(target, evidence).  Its probability is the conditional
  // P(target ∧ evidence) / P(evidence) = P(joint) / P(evidence).  Both
  // sub-tokens are ordinary semiring gates already in the store (the joint
  // is materialised at construction), so each is evaluated by an ordinary
  // recursive call -- correlation between target and evidence is exact
  // because content-addressing makes a shared base tuple the same input
  // gate in both circuits.  Impossible evidence (P(evidence) = 0) yields
  // SQL NULL.  The gate is terminal: a conditioned token can never be a
  // child of a semiring gate (the constructors refuse it), so we only ever
  // meet it at the root here.
  if(gc.getGateType(gc_root) == gate_conditioned) {
    const auto &w = gc.getWires(gc_root);
    if(w.size() == 2)
      provsql_error("probability_evaluate: this is a conditioned distribution "
                    "(a random_variable / agg_token X | C), not a Boolean "
                    "event; query it with expected / variance / moment / "
                    "support, which report the conditional distribution");
    if(w.size() != 3)
      provsql_error("probability_evaluate: malformed conditioned gate "
                    "(expected 3 children [target, evidence, joint], got %zu)",
                    w.size());
    pg_uuid_t evidence = string2uuid(gc.getUUID(w[1]));
    pg_uuid_t joint    = string2uuid(gc.getUUID(w[2]));
    bool ev_null = false, jt_null = false;
    double pe = DatumGetFloat8(
                  probability_evaluate_internal(evidence, method, args, &ev_null));
    if(ev_null || pe == 0.) {
      if(isnull != nullptr)
        *isnull = true;
      return (Datum) 0;          // impossible (or undefined) evidence -> NULL
    }
    double pj = DatumGetFloat8(
                  probability_evaluate_internal(joint, method, args, &jt_null));
    if(jt_null) {
      if(isnull != nullptr)
        *isnull = true;
      return (Datum) 0;
    }
    double r = pj / pe;
    if(r > 1.) r = 1.; else if(r < 0.) r = 0.;
    PG_RETURN_FLOAT8(r);
  }

  // Möbius-inversion route (safe-UCQ Möbius cancellation): a gate_mobius root
  // is a signed combination Σ_i coeff_i · P(child_i) over certified-independent
  // islands -- a probability-only shortcut layered over the normal provenance,
  // which it carries as a designated "L:<uuid>" lineage child (modelled on
  // 'inversion-free').  The default / exact / empty request and the granted-
  // tolerance paths (relative / additive) run the fast Möbius route, as does an
  // explicit 'mobius': the route is exact and linear, so it trivially meets any
  // tolerance -- "exact when cheap", which is exactly what those paths want, and
  // it avoids falling through to an FPRAS on the (#P-hard) literal lineage.  Any
  // OTHER named method is evaluated on the literal lineage (the same exact
  // probability via, e.g., possible-worlds or monte-carlo -- slower, but the
  // user keeps every method).
  if(gc.getGateType(gc_root) == gate_mobius) {
    const bool is_path =
      method.empty() || method == "default" || method == "exact"
      || method == "relative" || method == "additive";
    if(is_path || method == "mobius") {
      BooleanCircuit dummy;
      gate_t dummygate{};
      std::unordered_map<gate_t, gate_t> dummymap;
      provsql::EvalContext ctx{&gc, gc_root, token, dummy, dummygate, &dummymap,
                               /*inv_free_cert=*/false, args,
                               /*explicitly_named=*/!is_path, 0, 0};
      double r = provsql::MethodCatalog::instance().byName("mobius")->evaluate(
          ctx, provsql::Tolerance{});
      // This route returns early (below the main dispatch's recording block),
      // so record the method here -- otherwise last_eval_method stays empty.
      record_last_eval_method(ctx.actual_method);
      PG_RETURN_FLOAT8(r);
    }
    // Another named method: fall through to the literal lineage (the "L:"
    // child, read from the raw circuit) and recurse with the requested method.
    const std::string lineage = mobiusLineageOf(token);
    if(lineage.empty())
      provsql_error("method '%s': this Möbius-route token carries no literal "
                    "lineage (it was built measure-only); only the default / "
                    "'mobius' method applies", method.c_str());
    return probability_evaluate_internal(string2uuid(lineage), method, args,
                                         isnull);
  }

  // Inversion-free tractability certificate: the planner wraps the per-row
  // provenance root in a transparent annotation gate carrying the serialised
  // SafeCert recipe.  Its presence routes the default probability chain through
  // the structured-d-DNNF builder (after independentEvaluation, before
  // tree-decomposition) and is required by the explicit 'inversion-free'
  // method.  The recipe is read here (early, before the simplifier passes); the
  // per-input order keys are collected at the dispatch point, where the
  // GenericCircuit->BooleanCircuit mapping is available.
  bool inv_free_cert = false;
  {
    std::string ex = gc.getExtra(gc_root);
    if (!ex.empty() && ex[0] == SAFE_CERT_EXTRA_PREFIX_RECIPE) {
      SafeCert *cert = safe_cert_parse(ex.c_str());
      if (cert != nullptr && cert->kind == CERT_INVERSION_FREE) {
        inv_free_cert = true;
        // Internal per-evaluation diagnostic (the certificate round-trips from
        // the planner), not a result-comprehension message: keep it at the
        // detector's debug-trace level (>= 30) so it stays out of the level-5
        // floor the Studio eval strip applies.
        if (provsql_verbose >= 30)
          provsql_notice("inversion-free certificate read back from circuit "
                         "root: %d atoms, %d classes, root_class=%d",
                         cert->natoms, cert->nclasses, cert->root_class);
      }
    }
  }

  // Resolve every RV / HAVING comparator into Boolean structure via the
  // single shared pipeline (value simplifier + island decomposer +
  // AnalyticEvaluator + the closed-form HAVING cmp evaluators + the
  // always-true rewrite).  The probability path runs the full pipeline;
  // the scalar-moment path calls the same function with simplify off (see
  // ComparatorResolution.h).  The methods that sample the circuit to the
  // accuracy requested sample the correlated comparators too.
  const bool samples_circuit =
    method == "relative" || method == "additive"
    || method == "stopping-rule" || method == "monte-carlo";
  provsql::resolveComparators(gc, gc_root, /*simplify=*/true,
                              samples_circuit
                                ? provsql::CorrelatedComparators::Leave
                                : provsql::CorrelatedComparators::Tabulate);
  /* After every resolution pass has run, any gate_rv left in the
   * circuit reaches the BoolExpr translation in getBooleanCircuit
   * unchanged; that walk recurses into the surrounding gate_cmp and
   * calls semiring.value() on the gate_value side, producing the
   * generic "This semiring does not support value gates." error.
   * Detect that here and raise a message that names the actual
   * root cause: the analytical evaluators couldn't fold the RV
   * leaves away, and the MC fallback that would have decided the
   * surrounding cmp is either disabled (rv_mc_samples = 0) or
   * wasn't able to close the gap.  HAVING-style cmps over gate_agg
   * don't contain gate_rv, so this check leaves them for
   * provsql_having. */
  /* The empty / "default" request lets the system choose the mechanism,
   * so it may silently fall back to Monte Carlo for comparators the
   * analytic pre-passes deliberately leave unresolved.  An explicit
   * "exact" request is a contract for an exact value and must NOT be
   * quietly downgraded to an MC estimate; it raises like a named method. */
  const bool mc_default = method.empty() || method == "default";
  if (method != "monte-carlo" && method != "stopping-rule"
      && method != "relative" && method != "additive"
      && provsql::circuitHasRV(gc, gc_root)) {
    if (provsql_rv_mc_samples <= 0) {
      provsql_error(
        "probability_evaluate: a comparison over random variables "
        "could not be resolved analytically; raise "
        "provsql.rv_mc_samples above 0 to enable the Monte Carlo "
        "fallback, or call probability_evaluate(..., 'monte-carlo', "
        "<n>) directly");
    } else if (!mc_default) {
      provsql_error(
        "probability_evaluate: a comparison over random variables "
        "could not be resolved analytically and the hybrid evaluator "
        "left it unresolved; call probability_evaluate(..., "
        "'monte-carlo', <n>) directly for an MC estimate");
    }
    /* Default request with the MC budget available: the comparators the
     * analytic pre-passes deliberately left unresolved (a mixture cmp
     * whose selector is shared / compound, or another intricate
     * correlated shape) are handled by the RV-aware whole-circuit Monte
     * Carlo sampler, which couples every shared leaf and selector per
     * iteration.  Fall through; the dispatch below passes
     * mc_fallback = mc_default so booleanSubcircuitProbability routes
     * to monteCarloRV. */
  }

  /* A comparison or an aggregation the resolution passes left in the
   * circuit: the Boolean view of it (getBooleanCircuit, through
   * provsql_having) enumerates the subsets of the comparison's own
   * contributors, one Boolean term each -- millions of gates for the rank of
   * a row among 21 candidates, where the contributors read the same handful
   * of input tuples.  With fewer inputs than a comparison has contributions,
   * enumerate the worlds of the inputs on the circuit as it is instead:
   * exact, and 2^n evaluations of a circuit of its original size.  With as
   * many inputs or fewer, the resolution is the cheaper of the two (and its
   * closed forms cheaper still), so it keeps the circuit.  An explicitly
   * named method keeps its own route. */
  {
    const bool named = !(method.empty() || method == "default");
    const unsigned contributions = maxAggContributions(gc, gc_root);
    /* A contribution that is itself an aggregate result: the resolution passes
     * decline it whatever the number of contributions, so the comparison of
     * the counts below does not apply and the enumeration is the only exact
     * route.  It gets the whole bound. */
    const bool nested_agg = provsql::circuitHasNestedAggValue(gc, gc_root);
    if((!named || method == kPossibleWorldsAgg) && contributions > 0) {
      /* At most as many inputs as the resolution would have contributions to
       * enumerate subsets of, and never more than the bound */
      const unsigned cap =
        (named || nested_agg)
          ? kPossibleWorldsAggMaxInputs
          : std::min(kPossibleWorldsAggMaxInputs, contributions - 1);
      std::optional<double> p;
      try {
        p = provsql::enumerateBooleanProbability(gc, gc_root, cap);
      } catch(const CircuitException &) {
        if(named) throw;
        p = std::nullopt;             /* a gate it cannot evaluate: fall back */
      }
      if(p) {
        record_last_eval_method(kPossibleWorldsAgg);
        return Float8GetDatum(*p);
      }
      if(named)
        provsql_error("probability_evaluate: method %s needs a circuit whose "
                      "only random sources are at most %u input tuples",
                      kPossibleWorldsAgg, kPossibleWorldsAggMaxInputs);
    }
  }

  double result;
  // Records which probability method actually produced the result, so it can
  // be exposed through the provsql.last_eval_method GUC (useful when method
  // is left empty and the default auto-selection picks one).
  string actual_method;

  try {
    provsql_interrupt_scope interrupt_scope;
    // GenericCircuit-level estimators (the relative / additive paths and their
    // explicit-method aliases) run before the BoolExpr translation in
    // getBooleanCircuit (which drops gate_rv and rejects RV gate_cmp), so they
    // sit at the top here rather than in the BooleanCircuit method catalog.
    //
    // 'relative' / 'stopping-rule': whole-circuit (eps,delta)-RELATIVE
    // probability via the Dagum-Karp-Luby-Ross stopping rule (the universal
    // relative estimator -- plain Boolean / RV / HAVING agg).  The 'relative'
    // path first tries an exact result when one is cheaply available.
    if(method == "relative" || method == "additive") {
      // Three-path tolerance request, routed through the SAME cost chooser as the
      // exact path -- just with a wider admissible set (toleranceAdmits): a
      // 'relative' request's portfolio is the exact methods (exact when cheaper) +
      // the relative estimators (karp-luby on a DNF, the universal stopping rule);
      // 'additive' additionally admits fixed-sample monte-carlo.  The chooser picks
      // the cheapest, so a tuple-independent circuit resolves exactly via
      // 'independent', a small DNF exactly via 'sieve', and a hard/large circuit
      // falls to the bounded-cost estimator -- generalising the old
      // independent-only "exact when cheaper" to the whole exact portfolio.
      const provsql::ToleranceKind tk = (method == "relative")
          ? provsql::ToleranceKind::Relative
          : provsql::ToleranceKind::Additive;
      SampleSpec s = parse_sample_spec(parse_method_args(args), method.c_str());
      provsql::Tolerance tol{tk, s.eps, s.delta};

      // Delegate to the single Boolean-probability entry point under this
      // tolerance: it runs the exact portfolio through the Boolean view when
      // one can be built (a tuple-independent circuit resolves exactly via
      // 'independent', a small DNF via 'sieve'), and the (eps,delta)
      // generic-circuit estimator (stopping rule for 'relative', fixed-sample
      // monteCarloRV for 'additive') on an RV / large-aggregate circuit.
      result = provsql::booleanSubcircuitProbability(
        gc, gc_root, /*method=*/"", args, inv_free_cert, tol,
        /*mc_fallback=*/false, &actual_method);
    } else if(method == "stopping-rule") {
      run_stopping_rule(gc, gc_root, parse_method_args(args), result,
                        actual_method);
    } else if(method == "monte-carlo"
              && (provsql::circuitHasRV(gc, gc_root)
                  || provsql::circuitHasUnresolvedSampleableAgg(gc, gc_root)
                  || provsql::circuitHasFixpoint(gc, gc_root))) {
      // RV-aware (fixed-sample, additive) Monte Carlo.  Also the route for a
      // surviving sample-faithful HAVING comparator (any aggregate -- the
      // apx-safe corner): the sampler evaluates the gate_agg directly, so a
      // large-magnitude aggregate is estimated without the non-terminating
      // threshold-lineage expansion.
      unsigned long samples = monte_carlo_samples(parse_method_args(args));
      result = provsql::monteCarloRV(gc, gc_root, static_cast<int>(samples));
    } else if(mc_default && provsql::circuitHasRV(gc, gc_root)) {
      // Default request over a circuit that still carries random-variable
      // comparators after the analytic pre-passes: those are the shapes
      // the pre-passes deliberately declined to marginalise (a mixture cmp
      // whose selector is shared with the rest of the circuit, or another
      // intricate correlated form).  The RV-aware whole-circuit Monte Carlo
      // sampler is the correct, general evaluator -- it couples every
      // shared base RV and mixture selector per iteration.  Only the empty
      // / "default" request falls back here; an explicit "exact" request
      // was already refused above rather than silently downgraded to MC.
      result = provsql::monteCarloRV(
        gc, gc_root, static_cast<int>(provsql_rv_mc_samples));
      actual_method = "monte-carlo";
    } else {
      // Boolean-circuit path: the single central entry point builds the
      // Boolean view (HAVING semantics + BoolExpr translation) and runs the
      // method portfolio (chooseAndRun for the empty / "default" / "exact"
      // aliases, byName otherwise).  mc_fallback is false here so an
      // unresolved RV comparator surfaces its diagnostic rather than
      // silently sampling (the moment path opts into the MC fallback).
      result = provsql::booleanSubcircuitProbability(
        gc, gc_root, method, args, inv_free_cert, provsql::Tolerance{},
        /*mc_fallback=*/false, &actual_method);
    }
  } catch(CircuitException &e) {
    // If the exception was raised because a query cancel or statement
    // timeout is pending (the in-process loops throw "Interrupted" off the
    // provsql_interrupted flag rather than longjmp through their C++ stack),
    // let PG report its native 57014 with the specific reason instead of the
    // generic "Interrupted".  For any other CircuitException no cancel is
    // pending, so CHECK_FOR_INTERRUPTS is a no-op and we report it as-is.
    // The scope has restored the handler as the try was left.
    provsql_cancel_if_interrupted();
    provsql_error("%s", e.what());
  }

  // Record the method just used (see record_last_eval_method) so callers can
  // inspect which evaluation strategy the default auto-selection settled on.
  record_last_eval_method(actual_method);

  // Avoid rounding errors that make probability outside of [0,1]
  if(result>1.)
    result=1.;
  else if(result<0.)
    result=0.;

  PG_RETURN_FLOAT8(result);
}

/** @brief PostgreSQL-callable wrapper for probability_evaluate(). */
Datum probability_evaluate(PG_FUNCTION_ARGS)
{
  provsql_sync_tool_registry();  // honour persisted tool-registry overrides
  try {
    provsql_interrupt_scope interrupt_scope;
    Datum token = PG_GETARG_DATUM(0);
    string method;
    string args;

    if(PG_ARGISNULL(0))
      PG_RETURN_NULL();

    if(!PG_ARGISNULL(1)) {
      text *t = PG_GETARG_TEXT_P(1);
      method = string(VARDATA(t),VARSIZE(t)-VARHDRSZ);
    }

    if(!PG_ARGISNULL(2)) {
      text *t = PG_GETARG_TEXT_P(2);
      args = string(VARDATA(t),VARSIZE(t)-VARHDRSZ);
    }

    bool isnull = false;
    Datum result =
      probability_evaluate_internal(*DatumGetUUIDP(token), method, args, &isnull);
    if(isnull)
      PG_RETURN_NULL();
    return result;
  } catch(const semiring::SemiringGateException &e) {
    provsql_cancel_if_interrupted();
    /* A gate the resolution passes left for the semiring itself: a
     * comparison of aggregate results none of them could resolve, whose
     * value gates the Boolean translation then meets.  A shape ProvSQL does
     * not support, not an internal error. */
    provsql_unsupported(PROVSQL_GAP, "comparison-unresolved", "probability_evaluate: a comparison ProvSQL could not "
                        "resolve remains in the circuit (%s): supported are a "
                        "comparison of an aggregate with a constant, between "
                        "numeric aggregates, and between two array_agg results",
                        e.what());
  } catch(const std::exception &e) {
    provsql_cancel_if_interrupted();
    provsql_error("probability_evaluate: %s", e.what());
  } catch(...) {
    provsql_cancel_if_interrupted();
    provsql_error("probability_evaluate: Unknown exception");
  }

  PG_RETURN_NULL();
}

/**
 * @brief PostgreSQL-callable wrapper for the d-tree leaf bound:
 *        @c probability_bounds(token uuid, OUT lower float8, OUT upper float8).
 *
 * Returns a cheap certified interval @c [lower,upper] with @c lower ≤ Pr ≤ upper
 * for the probability of the DNF-shaped circuit rooted at @p token, via
 * @c BooleanCircuit::dnfBounds (Olteanu-Huang-Koch Fig. 3).  Errors when the circuit
 * is not a monotone DNF over input leaves (the leaf-bound heuristic is
 * DNF-specific); the future d-tree engine will recurse on non-DNF roots.
 */
Datum probability_bounds(PG_FUNCTION_ARGS)
{
  provsql_sync_tool_registry();
  try {
    provsql_interrupt_scope interrupt_scope;
    if(PG_ARGISNULL(0))
      PG_RETURN_NULL();
    pg_uuid_t token = *DatumGetUUIDP(PG_GETARG_DATUM(0));

    gate_t root;
    BooleanCircuit c = getBooleanCircuit(token, root);

    std::vector<gate_t> clause_roots;
    std::vector<std::set<gate_t> > supports;
    if(!c.dnfShape(root, clause_roots, supports))
      provsql_error("probability_bounds applies only to a DNF-shaped circuit "
                    "(a monotone OR-of-ANDs over input leaves); negation, "
                    "comparison, aggregation, random-variable and "
                    "multivalued-input gates are not supported");

    double lower, upper;
    c.dnfBounds(supports, lower, upper);

    TupleDesc tupdesc;
    if(get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
      provsql_error("probability_bounds: expected composite return type");
    tupdesc = BlessTupleDesc(tupdesc);

    Datum values[2] = { Float8GetDatum(lower), Float8GetDatum(upper) };
    bool nulls[2] = { false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
  } catch(const std::exception &e) {
    provsql_cancel_if_interrupted();
    provsql_error("probability_bounds: %s", e.what());
  } catch(...) {
    provsql_cancel_if_interrupted();
    provsql_error("probability_bounds: Unknown exception");
  }

  PG_RETURN_NULL();
}
