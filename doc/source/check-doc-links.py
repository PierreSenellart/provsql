#!/usr/bin/env python3
"""Check coherence between :sqlfunc:/:cfunc: references, function maps, and Doxygen output."""

import re
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).parent
USER_DOCS = SCRIPT_DIR / "user"
DEV_DOCS = SCRIPT_DIR / "dev"
CONF_PY = SCRIPT_DIR / "conf.py"
DOXYGEN_SQL_HTML = SCRIPT_DIR.parent / "doxygen-sql" / "html"
DOXYGEN_C_HTML = SCRIPT_DIR.parent / "doxygen-c" / "html"

errors = []
conf_text = CONF_PY.read_text()

# ============================================================================
# :sqlfunc: checks
# ============================================================================

# 1. Extract all :sqlfunc: references from .rst files (user + dev docs)
sql_refs = set()
for doc_dir in [USER_DOCS, DEV_DOCS]:
    if doc_dir.exists():
        for rst in doc_dir.glob("*.rst"):
            for match in re.finditer(r":sqlfunc:`([^`]+)`", rst.read_text()):
                sql_refs.add(match.group(1).rstrip("()"))

# 2. Extract _SQL_FUNC_MAP keys and URLs from conf.py
sql_map_block = conf_text.split("_SQL_FUNC_MAP")[1].split("}")[0]
sql_map_entries = {}
for match in re.finditer(r"'([^']+)'\s*:\s*'([^']+)'", sql_map_block):
    sql_map_entries[match.group(1)] = match.group(2)

# 3. Check: every :sqlfunc: ref has an entry in the map
for ref in sorted(sql_refs):
    if ref not in sql_map_entries:
        errors.append(f":sqlfunc:`{ref}` used in docs but missing from _SQL_FUNC_MAP in conf.py")

# 4. Check: every map entry is referenced in docs
for func in sorted(sql_map_entries):
    if func not in sql_refs:
        errors.append(f"_SQL_FUNC_MAP['{func}'] is not referenced by any :sqlfunc: in the documentation")

# 5. Check: every map entry points to an existing Doxygen anchor
for func, url in sorted(sql_map_entries.items()):
    parts = url.split("#")
    if len(parts) != 2:
        errors.append(f"_SQL_FUNC_MAP['{func}']: URL has no anchor: {url}")
        continue
    html_file = DOXYGEN_SQL_HTML / parts[0].split("/doxygen-sql/html/")[-1]
    anchor = parts[1]
    if not html_file.exists():
        errors.append(f"_SQL_FUNC_MAP['{func}']: HTML file not found: {html_file}")
        continue
    html_text = html_file.read_text()
    if f'id="{anchor}"' not in html_text and f'name="{anchor}"' not in html_text:
        errors.append(f"_SQL_FUNC_MAP['{func}']: anchor #{anchor} not found in {html_file.name}")

# 6. Check: every Doxygen SQL function is in the map (or explicitly excluded)
INTERNAL_FUNCTIONS = {
    # tie check of the order-dependent aggregates (array_agg, string_agg, ...),
    # inserted by the rewriter.
    'order_determined', 'order_determined_transfn', 'order_determined_finalfn',
    'order_checked',
    # bitmask helpers behind the subset semirings (sr_subset, sr_clearance,
    # sr_consent and their predicates); users call those.
    'subset_evaluate', 'subset_labels', 'subset_member', 'subset_settling',
    # C entry points behind sr_tropical_paths and sr_best_path; users call
    # those.
    'provenance_evaluate_tropical_paths', 'provenance_evaluate_best_path',
    # jsonb backing function for the tseytin_cnf_mapping SRF; users call
    # tseytin_cnf_mapping (which is in _SQL_FUNC_MAP), not this directly.
    'tseytin_cnf_mapping_json',
    # C entry point behind the polymorphic quantile dispatcher; users call
    # quantile.
    'rv_quantile',
    # gathering / validation helpers behind the rewriter's reachability
    # route (eval_reachability); users never call these directly.
    'gather_reachability_edges', 'gather_reachability_sources',
    'token_conjunctive_leaves',
    # assumption-marker constructor: called by the rewriters and by the
    # reachability route, not (normally) by users;
    # assume_boolean is its documented compatibility wrapper.
    'provenance_assume',
    # Triggers
    'insert_statement_trigger',
    'update_statement_trigger', 'delete_statement_trigger',
    # agg_token type internals (I/O, casts, operators)
    'agg_token_in', 'agg_token_out', 'agg_token_cast', 'token_typanalyze',
    'agg_token_to_float', 'agg_token_to_float8',
    'agg_token_to_int', 'agg_token_to_int4', 'agg_token_to_int8',
    'agg_token_to_numeric', 'agg_token_to_bool',
    'agg_token_to_text', 'agg_token_uuid',
    'agg_token_eq_numeric', 'agg_token_ne_numeric',
    'agg_token_lt_numeric', 'agg_token_le_numeric',
    'agg_token_gt_numeric', 'agg_token_ge_numeric',
    'agg_token_comp_numeric',
    'numeric_eq_agg_token', 'numeric_ne_agg_token',
    'numeric_lt_agg_token', 'numeric_le_agg_token',
    'numeric_gt_agg_token', 'numeric_ge_agg_token',
    'numeric_comp_agg_token',
    'agg_token_eq_text', 'agg_token_ne_text', 'agg_token_comp_text',
    'text_eq_agg_token', 'text_ne_agg_token', 'text_comp_agg_token',
    # agg_token arithmetic and agg-vs-agg comparison operator backends:
    # invoked through the SQL operators + - * / < <= = <> >= > on agg_token
    # (used to lower HAVING arithmetic into gate_arith / gate_cmp), never
    # called by name -- the user-facing surface is the aggregates and the
    # comparison, not these procedures.  Mirrors the random_variable_* block
    # below.  agg_token_make / agg_value_gate / agg_token_value are the
    # internal helpers those operator bodies call.
    'agg_token_plus', 'agg_token_minus', 'agg_token_times', 'agg_token_div',
    'agg_token_intdiv', 'agg_token_intdiv_numeric', 'numeric_intdiv_agg_token',
    'agg_token_neg',
    'agg_token_plus_numeric', 'agg_token_minus_numeric',
    'agg_token_times_numeric', 'agg_token_div_numeric',
    'agg_token_pow_numeric',
    'numeric_plus_agg_token', 'numeric_minus_agg_token',
    'numeric_times_agg_token', 'numeric_div_agg_token',
    'agg_token_eq_agg_token', 'agg_token_ne_agg_token',
    'agg_token_lt_agg_token', 'agg_token_le_agg_token',
    'agg_token_gt_agg_token', 'agg_token_ge_agg_token',
    'agg_token_comp_agg_token',
    # Doxygen CREATE OPERATOR artefacts (<procedure>_<rightarg> shape).
    'agg_token_op_agg_token', 'agg_token_op_numeric', 'numeric_op_agg_token',
    'agg_token_make', 'agg_value_gate', 'agg_token_value', 'agg_arith_make',
    # The type an agg_token's value has, and the type the arithmetic over
    # them answers in: read by agg_arith_make to record it on the gate and by
    # agg_token_value_text to read the value in it, never by a user.
    'agg_token_value_type', 'agg_arith_result_type',
    # The agg_token counterparts of the built-in numeric functions: the
    # rewriter swaps round(avg(x)), abs(sum(x)), sum(x)::numeric and so on to
    # these, so that the rounding or the conversion becomes a gate instead of
    # a computation on a frozen value.  They are named provsql_<name> rather
    # than <name> so that a user's own round() or abs() is never captured by
    # them; only the rewriter writes their names.  agg_transcendental is the
    # helper the sqrt/ln/exp ones share, which reads the value in the type the
    # gate records so the answer matches plain SQL digit for digit.
    'provsql_round', 'provsql_floor', 'provsql_ceil', 'provsql_ceiling',
    'provsql_abs', 'provsql_sqrt', 'provsql_ln', 'provsql_exp',
    'provsql_power', 'provsql_pow',
    'provsql_numeric', 'provsql_float8', 'provsql_float4',
    'provsql_int8', 'provsql_int4', 'provsql_int2',
    'agg_transcendental',
    # Recursive-CTE fixpoint drivers: invoked by the planner hook
    # (lower_recursive_cte) when lowering a WITH RECURSIVE query, never
    # called directly by users.  eval_reachability is the
    # decomposition-aligned route (bounded-treewidth data), backed by
    # reachability_materialize.
    'eval_recursive_system', 'resolve_fix_system', 'fixpoint_token',
    'eval_recursive_all', 'eval_reachability',
    'reachability_materialize',
    'reachability_materialize_hops', 'reachability_materialize_any',
    'reachability_materialize_cover',
    'plant_reach_any_groups', 'plant_reach_cover',
    'planted_scope', 'plant_canonical',
    # C backend of nonzero's default mode; users call nonzero()/present()
    'true_nonzero',
    # Window ranks: built by the rewriter for rank() / dense_rank() /
    # row_number() over tracked relations, never called by users.
    'row_number_as_rank', 'ntile_as_rank', 'agg_token_null_event', 'agg_gate_null_event', 'agg_count_can_be_zero', 'window_distinct_tokens', 'plain_truth', 'agg_token_plain_text',
    'agg_token_frozen_value', 'agg_token_explode_children',
    'agg_possible_values',
    'agg_gate_value_missing',
    'agg_gate_value_text',
    'provenance_semimod_flat', 'provenance_semimod_nested',
    'provenance_contributions_cat',
    # Internal circuit operations
    'provenance_plus', 'provenance_times', 'provenance_monus',
    'provenance_project', 'provenance_eq', 'provenance_cmp',
    'provenance_arith',
    'provenance_delta',
    'provenance_evaluate_compiled',
    # Internal constants and utilities
    'uuid_ns_provsql',
    'reset_constants_cache', 'get_nb_gates',
    # Internal circuit inspection
    'sub_circuit_for_where', 'sub_circuit_with_desc',
    # Row type returned by sub_circuit_with_desc
    'gate_with_desc',
    # Internal gate manipulation (set_* are dangerous for users)
    # Internal plumbing for the safe-query optimisation: callers go
    # through add_provenance / remove_provenance / repair_key and the
    # provsql_cleanup_table_info event trigger.
    'set_table_info', 'remove_table_info', 'get_table_info',
    'cleanup_table_info', 'provsql_cleanup_table_info',
    # The provsql.table_info configuration table and the row trigger that
    # keeps each backend's metadata cache honest; users read the table,
    # nobody calls the trigger.
    'table_info', 'table_info_invalidate',
    # Replacement-leaf bookkeeping: replace_input / replace_block declare
    # the gate they just minted so provenance_guard can tell it from an
    # arbitrary UUID.  Not a user-facing pair.
    'note_fresh_leaf', 'is_fresh_leaf',
    # Doxygen picks the DEFAULT of circuit_cleanup(dry_run BOOLEAN
    # DEFAULT false) up as if it were a function.
    'false',
    # Transition functions for aggregates
    'choose_function',
    # array_agg with {} over no rows, used by the rewriting of ARRAY(SELECT
    # ...), and its transition function
    'array_collect', 'array_collect_step',
    'union_tstzintervals_plus', 'union_tstzintervals_plus_state',
    'union_tstzintervals_times', 'union_tstzintervals_times_state',
    'union_tstzintervals_monus',
    # Temporal internals
    'update_provenance',
    # Columns of the documented update_provenance history table, surfaced by
    # the plpgsql filter as members of the `provsql` namespace.  Not callable
    # functions; users read the table (or the time_validity_view), not these.
    'provsql', 'query', 'query_type', 'ts', 'username', 'valid_time',
    # `value` is the column alias the filter picks up from the
    # time_validity_view `CREATE VIEW ... AS SELECT valid_time AS value`
    # definition; a mapping column, not a callable function.
    'value',
    # GUC variables (not functions)
    'aggtoken_text_as_uuid', 'tool_search_path', 'boolean_provenance',
    # random_variable type internals (I/O, internal builder,
    # parameter-validation helper)
    'random_variable_in', 'random_variable_out',
    'random_variable_make',
    'is_finite_float8',
    # (User-facing constructors for continuous random variables –
    # 'normal', 'uniform', 'exponential', 'erlang', 'as_random',
    # 'mixture', 'categorical' – now promoted to _SQL_FUNC_MAP and
    # referenced from doc/source/user/continuous-distributions.rst.)
    # Continuous-distributions GUC variables (introspected by Doxygen
    # through the SQL `SET` / `RESET` documentation pages).
    'monte_carlo_seed', 'rv_mc_samples', 'simplify_on_load',
    'hybrid_evaluation',
    # 'active' is the provsql.active GUC (planner-hook master switch),
    # mentioned as `provsql.active` in several doc comments; not a function.
    'active',
    # Order statistics over random_variable: 'greatest' / 'least' are the
    # same-row constructors (documented in prose in the continuous-distributions
    # chapter; the bare GREATEST / LEAST grammar is lifted over RV arguments by
    # the planner hook).  'random_variable_btree_cmp' is the btree comparison
    # support that only exists so that grammar parses -- it always raises.
    # 'extremum_rv_ffunc' / 'max_rv_ffunc' / 'min_rv_ffunc' are the min / max
    # aggregate final functions, like sum_rv_ffunc; 'rv_case' / 'provenance_case'
    # are the CASE-over-RV builders behind the planner-hook rewrite.
    'greatest', 'least', 'random_variable_btree_cmp',
    # 'agg_token_btree_cmp' is the btree comparison support of agg_token: it
    # orders two aggregate results by the value each carries, and the manual
    # describes that ordering in prose rather than by name.
    'agg_token_btree_cmp',
    'extremum_rv_ffunc', 'max_rv_ffunc', 'min_rv_ffunc',
    'rv_case', 'provenance_case',
    # ('simplified_circuit_subgraph' and 'rv_histogram' are now in
    # _SQL_FUNC_MAP, referenced from the user manual.)
    # random_variable arithmetic and comparison operator implementations
    # (invoked through the SQL operators + - * / ^ < <= = <> >= >, not
    # called by name; 'pow' / 'power' are their documented function
    # spellings and are in _SQL_FUNC_MAP, but 'random_variable_pow' -- the
    # '^' operator procedure they and the operator share -- is internal).
    'random_variable_plus', 'random_variable_minus',
    'random_variable_times', 'random_variable_div',
    'random_variable_neg', 'random_variable_pow',
    'random_variable_lt', 'random_variable_le', 'random_variable_eq',
    'random_variable_ne', 'random_variable_ge', 'random_variable_gt',
    'random_variable_cmp_placeholder',
    'random_variable_cmp_oid',
    # Doxygen synthesises one symbol per `CREATE OPERATOR` declaration
    # in the form <procedure>_<rightarg>; for the random_variable
    # comparison and arithmetic operators the right argument is also
    # random_variable, hence the doubled-name shape.  These are not
    # callable SQL functions; the underlying procedures live above.
    'random_variable_lt_random_variable',
    'random_variable_le_random_variable',
    'random_variable_eq_random_variable',
    'random_variable_ne_random_variable',
    'random_variable_ge_random_variable',
    'random_variable_gt_random_variable',
    'random_variable_op_random_variable',
    # Direct gate_cmp UUID constructors -- bypass the planner hook for
    # callers (mostly tests) that want a UUID instead of a boolean.
    'rv_cmp_lt', 'rv_cmp_le', 'rv_cmp_eq', 'rv_cmp_ne',
    'rv_cmp_ge', 'rv_cmp_gt',
    # Internal C entry points behind the polymorphic moment / support
    # SQL surface.  Not invoked by name -- callers go through expected /
    # variance / moment / central_moment / support, dispatched through
    # rv_moment for random_variable inputs and agg_raw_moment for
    # agg_token inputs; rv_support is the support() backend.
    'rv_moment', 'rv_support', 'agg_raw_moment',
    # C++ helper picked up by Doxygen because it lives in the `provsql`
    # namespace; it has no SQL-level binding.
    'compute_support',
    # ('variance' / 'moment' / 'central_moment' / 'support' /
    # 'rv_sample' / 'avg' / 'sum' / 'product' are now in
    # _SQL_FUNC_MAP, referenced from the continuous-distributions
    # user manual.)
    # SFUNC / FFUNC helpers behind the avg / sum / product RV
    # aggregates – not called directly.
    'avg_rv_ffunc', 'sum_rv_sfunc', 'sum_rv_ffunc', 'product_rv_ffunc',
    # Internal C entry point behind the random_variable aggregates above.
    'rv_aggregate_semimod',
    # Doxygen artefacts (not actual functions): 'org'/'sql'/'html' from
    # URLs, 'c' from `@c provsql.c` / `@c src/provsql.c` filename references
    # in the recursive-CTE lowering doc comments.
    'org', 'sql', 'html', 'c',
    # @param names from the knowledge-compilation helpers that Doxygen
    # surfaces as 'provsql.<name>' anchors. Not callable.
    'compilers', 'monte_carlo_samples', 'in_args', 'in_method', 'in_token',
    'weightmc_args',
    # External-tool registry internals: the tool_registry_list SRF (users go
    # through the `tools` view), the `tools` view and `tool_overrides` table
    # themselves, and the @param / column names Doxygen surfaces as
    # 'provsql.<name>' anchors.  The user-facing register_tool /
    # unregister_tool / set_tool_enabled / set_tool_preference are in
    # _SQL_FUNC_MAP, referenced from doc/source/user/tool-registry.rst.
    'tool_registry_list', 'tools', 'tool_overrides',
    'executable', 'input_formats', 'output_format', 'parser', 'argtpl',
    'argtpl_circuit', 'operations', 'preference', 'enabled', 'kind', 'name',
    'removed', 'dependencies', 'available', 'endpoint',
    # GUC referenced by name in the registry doc comments.
    'fallback_compiler',
    # Internal 1.11.0 machinery surfaced once the SQL Doxygen filter stopped
    # truncating provenance_gate: aggregate sfunc/ffunc, RV statistic /
    # percentile impls, operator implementations, conditioning / observation
    # internals, UCQ joint / Mobius helpers.  Not callable user API.
    'agg_avg_moment_exact', 'agg_case', 'agg_conditioned_target', 'agg_defined_event',
    'agg_gate_value', 'agg_guard_holds', 'agg_token_cond', 'agg_token_cond_predicate',
    'agg_token_op_boolean', 'agg_token_op_uuid', 'agg_token_to_random_variable', 'and_agg_sfunc',
    'boolean_op_boolean', 'cond_predicate', 'corr_rv_ffunc', 'covar_pop_rv_ffunc',
    'covar_samp_rv_ffunc', 'evidence_as_observation', 'mobius_compile_stats', 'mobius_or_null',
    'observe_atoms', 'percentile_cont_rv_ffunc', 'percentile_cont_rv_sfunc', 'predicate_cond_predicate',
    'provenance_mapping_registry', 'random_variable_cond', 'random_variable_cond_predicate', 'random_variable_op_boolean',
    'random_variable_op_uuid', 'reachability_compile_stats', 'reachability_evaluate', 'regular_indicator',
    'rv_aggregate_indicator', 'rv_conditioned_prov', 'rv_conditioned_target', 'rv_corr_impl',
    'rv_covar_pop_impl', 'rv_covar_samp_impl', 'rv_covariance', 'rv_correlation',
    'rv_entropy', 'rv_kl',
    'rv_mutual_information', 'rv_parametric1', 'rv_parametric2', 'rv_percentile_impl',
    'rv_percentile_impl_ffunc', 'rv_percentile_impl_sfunc', 'rv_percentile_make', 'rv_percentile_state',
    'rv_stat1_impl_sfunc', 'rv_stat1_sfunc', 'rv_stat2_impl_sfunc', 'rv_stat2_sfunc',
    'rv_stat_covar_pop_token', 'rv_stat_sqrt_token', 'rv_stat_sum_tokens', 'rv_stat_var_pop_token',
    'rv_stat_var_samp_token', 'rv_stddev_pop_impl', 'rv_stddev_samp_impl', 'rv_sum_or_null',
    'rv_sum_or_null_ffunc', 'stddev_pop_rv_ffunc', 'stddev_samp_rv_ffunc', 'ucq_joint_compile_stats',
    'ucq_joint_compile_stats_tracked', 'ucq_joint_gather', 'ucq_joint_materialize_tracked', 'ucq_joint_provenance_answer',
    'ucq_mobius_compile_stats', 'ucq_mobius_materialize_tracked', 'ucq_mobius_provenance_answer',
    # Diagnostics of the canonical form and of the cache of compiled d-DNNFs
    # (regression tests canonical_form, idp_fold, prob_cache); described in
    # the developer guide, not in the user guide.
    'circuit_canonical_form', 'circuit_island_key', 'prob_cache_reset',
    'prob_cache_stats',
}

if DOXYGEN_SQL_HTML.exists():
    doxygen_funcs = set()
    for html_file in DOXYGEN_SQL_HTML.glob("group__*.html"):
        # Match both the C-mode dot separator (provsql.name, emitted when
        # OPTIMIZE_OUTPUT_FOR_C takes effect) and the C++ scope separator
        # (provsql::name): some Doxygen builds render the filter-emitted
        # `namespace provsql` members with `::` rather than `.`, which would
        # otherwise let undocumented symbols slip through on those builds.
        for match in re.finditer(r'provsql(?:\.|::)([a-z0-9_]+)', html_file.read_text()):
            fname = match.group(1)
            if fname not in INTERNAL_FUNCTIONS:
                doxygen_funcs.add(fname)

    for func in sorted(doxygen_funcs):
        if func not in sql_map_entries:
            errors.append(f"Doxygen documents '{func}' but it is missing from _SQL_FUNC_MAP")

# ============================================================================
# :cfunc: checks
# ============================================================================

# 7. Extract all :cfunc: references from .rst files (dev + user docs)
c_refs = set()
for doc_dir in [DEV_DOCS, USER_DOCS]:
    if doc_dir.exists():
        for rst in doc_dir.glob("*.rst"):
            for match in re.finditer(r":cfunc:`([^`]+)`", rst.read_text()):
                c_refs.add(match.group(1).rstrip("()"))

# 8. Extract _C_FUNC_MAP keys and URLs from conf.py
c_map_block = conf_text.split("_C_FUNC_MAP")[1].split("}")[0]
c_map_entries = {}
for match in re.finditer(r"'([^']+)'\s*:\s*'([^']+)'", c_map_block):
    c_map_entries[match.group(1)] = match.group(2)

# 9. Check: every :cfunc: ref has an entry in the map
for ref in sorted(c_refs):
    if ref not in c_map_entries:
        errors.append(f":cfunc:`{ref}` used in docs but missing from _C_FUNC_MAP in conf.py")

# 10. Check: every map entry is referenced in docs
for func in sorted(c_map_entries):
    if func not in c_refs:
        errors.append(f"_C_FUNC_MAP['{func}'] is not referenced by any :cfunc: in the documentation")

# 11. Check: every map entry points to an existing Doxygen anchor
for func, url in sorted(c_map_entries.items()):
    parts = url.split("#")
    html_file = DOXYGEN_C_HTML / parts[0].split("/doxygen-c/html/")[-1]
    if not html_file.exists():
        errors.append(f"_C_FUNC_MAP['{func}']: HTML file not found: {html_file}")
        continue
    if len(parts) == 2:
        anchor = parts[1]
        html_text = html_file.read_text()
        if f'id="{anchor}"' not in html_text and f'name="{anchor}"' not in html_text:
            errors.append(f"_C_FUNC_MAP['{func}']: anchor #{anchor} not found in {html_file.name}")

# ============================================================================
# :cfile: checks
# ============================================================================

# 12. Extract all :cfile: references from .rst files
cfile_refs = set()
for doc_dir in [DEV_DOCS, USER_DOCS]:
    if doc_dir.exists():
        for rst in doc_dir.glob("*.rst"):
            for match in re.finditer(r":cfile:`([^`]+)`", rst.read_text()):
                cfile_refs.add(match.group(1))

# 13. Check: every :cfile: ref points to an existing Doxygen HTML page
#     (URL is computed from filename: _ -> __, . -> _8)
for ref in sorted(cfile_refs):
    base, ext = ref.rsplit('.', 1)
    doxy_name = base.replace('_', '__') + '_8' + ext + '.html'
    html_file = DOXYGEN_C_HTML / doxy_name
    if not html_file.exists():
        errors.append(f":cfile:`{ref}`: Doxygen page not found: {html_file}")

# ============================================================================
# :sqlfile: checks
# ============================================================================

# 14. Extract all :sqlfile: references from .rst files
sqlfile_refs = set()
for doc_dir in [DEV_DOCS, USER_DOCS]:
    if doc_dir.exists():
        for rst in doc_dir.glob("*.rst"):
            for match in re.finditer(r":sqlfile:`([^`]+)`", rst.read_text()):
                sqlfile_refs.add(match.group(1))

# 15. Check: every :sqlfile: ref points to an existing Doxygen HTML page
for ref in sorted(sqlfile_refs):
    base, ext = ref.rsplit('.', 1)
    doxy_name = base.replace('_', '__') + '_8' + ext + '.html'
    html_file = DOXYGEN_SQL_HTML / doxy_name
    if not html_file.exists():
        errors.append(f":sqlfile:`{ref}`: Doxygen page not found: {html_file}")

# ============================================================================
# Report
# ============================================================================

if errors:
    print("doc link check FAILED:", file=sys.stderr)
    for e in errors:
        print(f"  - {e}", file=sys.stderr)
    sys.exit(1)
else:
    print(f"doc link check OK: sqlfunc {len(sql_refs)} refs / {len(sql_map_entries)} map; "
          f"cfunc {len(c_refs)} refs / {len(c_map_entries)} map; "
          f"cfile {len(cfile_refs)} refs; "
          f"sqlfile {len(sqlfile_refs)} refs; all anchors valid.")
