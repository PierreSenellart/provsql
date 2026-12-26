\set ECHO none
\pset format unaligned

-- This test runs LAST. It drops the current extension (CASCADE drops
-- all provenance-tracked tables created by earlier tests), reinstalls
-- at the oldest supported version using the frozen
-- sql/provsql--1.0.0.sql fixture, and applies the full committed
-- chain of upgrade scripts up to the current default_version.
-- It exercises:
--   * the frozen 1.0.0 install-script fixture
--   * every sql/upgrades/provsql--*--*.sql script in order
--   * the DATA wildcard in Makefile.internal that ships them
--   * binary stability of the mmap format across versions

-- PostgreSQL < 12 disallows multiple ALTER TYPE ADD VALUE statements
-- inside a single multi-statement script (which is how an extension
-- upgrade runs).  The 1.4.0 -> 1.5.0 upgrade adds three new enum
-- values for the continuous-distribution gate types, so the in-place
-- upgrade test is skipped on those versions; fresh installs are
-- unaffected (the assembled install script is run differently).
-- pg_regress matches against extension_upgrade_1.out on the skip
-- path.
SELECT current_setting('server_version_num')::int >= 120000
  AS pg_supports_enum_upgrade
\gset
\if :pg_supports_enum_upgrade

SET client_min_messages = WARNING;
DROP EXTENSION provsql CASCADE;
RESET client_min_messages;

CREATE EXTENSION provsql VERSION '1.0.0';

SELECT extversion FROM pg_extension WHERE extname = 'provsql';

ALTER EXTENSION provsql UPDATE;

SELECT pe.extversion = ae.default_version AS upgrade_reached_default_version
  FROM pg_extension pe, pg_available_extensions ae
  WHERE pe.extname = 'provsql' AND ae.name = 'provsql';

-- Smoke test: basic provenance tracking still works after the upgrade.
SET search_path TO public, provsql;

CREATE TABLE upgrade_smoke (name text);
INSERT INTO upgrade_smoke VALUES ('alice'), ('bob'), ('carol');
SELECT add_provenance('upgrade_smoke');

SELECT create_provenance_mapping('upgrade_smoke_map', 'upgrade_smoke', 'name');

CREATE TABLE upgrade_result AS
  SELECT name, sr_formula(provenance(), 'upgrade_smoke_map') AS formula
  FROM upgrade_smoke;
SELECT remove_provenance('upgrade_result');
SELECT * FROM upgrade_result ORDER BY name;

-- 1.5.0 surface check: a closed-form moment evaluation. expected() of
-- a Normal(2, 1) is exactly 2, so this both exercises the new
-- random_variable type / gate_rv / Expectation evaluator and the
-- polymorphic expected dispatcher landed by this upgrade.
SELECT expected(provsql.normal(2, 1)) AS expected_normal_mean;

-- 1.6.0 surface check: a hierarchical CQ rewrite under
-- provsql.boolean_provenance over two tracked atoms (the rewriter
-- bails on single-atom shapes for lack of a root variable, so the
-- smoke needs two).  Exercises the upgrade-script chain that
-- installs gate_assumed + provenance_guard + the
-- per-table metadata seed for the freshly add_provenance'd
-- tables.  The probe asserts the per-row root is the safe-query
-- marker, which is only the case if every link in the chain
-- (enum value, assume_boolean function, set_table_info seed,
-- detector tightening) is in place.
CREATE TABLE upgrade_smoke_right (name text);
INSERT INTO upgrade_smoke_right VALUES ('alice'), ('bob'), ('carol');
SELECT add_provenance('upgrade_smoke_right');
SET provsql.provenance = 'boolean';
CREATE TABLE upgrade_safe_q AS
  SELECT l.name AS name, provenance() AS prov
    FROM upgrade_smoke l, upgrade_smoke_right r
   WHERE l.name = r.name
   GROUP BY l.name;
SELECT remove_provenance('upgrade_safe_q');
SELECT name, get_gate_type(prov) AS root_type
  FROM upgrade_safe_q ORDER BY name;
SET provsql.provenance = 'semiring';

-- 1.6.0 surface check: base-ancestor registry round-trip.  The
-- upgrade does NOT auto-seed metadata for pre-existing tracked
-- relations (they stay at OPAQUE-by-omission, which is the
-- conservative outcome; users opt in explicitly via
-- @c set_table_info / @c set_ancestors).  Here we just exercise
-- the new SQL surface on upgrade_smoke to confirm the registry
-- is callable post-upgrade.
SELECT set_table_info('upgrade_smoke'::regclass::oid, 'tid');
SELECT set_ancestors('upgrade_smoke'::regclass::oid,
                     ARRAY['upgrade_smoke'::regclass::oid]);
SELECT (get_table_info('upgrade_smoke'::regclass::oid)).kind
         AS post_upgrade_kind,
       get_ancestors('upgrade_smoke'::regclass::oid)
       = ARRAY['upgrade_smoke'::regclass::oid]
         AS post_upgrade_ancestry_roundtrip;

-- 1.7.0 surface check: the knowledge-compilation introspection surface
-- and the external-tool probe.  A SELECT DISTINCT collapses two tracked
-- rows into one plus over two input gates; tseytin_cnf_mapping (backed
-- by the new tseytin_cnf_mapping_json C binding) returns one row per
-- input, so the count is the number of provenance inputs (2).  This
-- exercises the new Tseytin-CNF surface in process, with no external
-- compiler.  tool_available('...') on a name that never resolves is the
-- env-independent probe for the new resolver binding.
CREATE TABLE upgrade_kc AS
  SELECT provenance() AS prov
  FROM (SELECT DISTINCT 1 AS one FROM upgrade_smoke WHERE name IN ('alice','bob')) t;
SELECT remove_provenance('upgrade_kc');
SELECT count(*) AS tseytin_input_vars
  FROM upgrade_kc, LATERAL tseytin_cnf_mapping(prov);
SELECT tool_available('provsql-no-such-tool') AS bogus_tool_available;

-- 1.8.0 surface check: the inversion-free annotation wrapper and the
-- external-tool registry, the two headline additions.  annotate() creates
-- a gate of the new 'annotation' enum value; round-tripping it through
-- get_gate_type confirms the upgrade reset the constants cache so the
-- freshly-added value resolves (otherwise create_gate raises "Invalid gate
-- type").  count(*) on the tools view confirms the compiled tool seed is
-- queryable post-upgrade (the seed is env-independent, so the > 0 probe is
-- deterministic regardless of which compilers happen to be installed).
SELECT get_gate_type(annotate(gate_one(), 'cert')) AS annotation_gate_type;
SELECT count(*) > 0 AS tool_registry_seeded FROM tools;

-- 1.9.0 surface check: empty-group-faithful scalar aggregation.  A scalar (no
-- GROUP BY) aggregate now calls the 5-argument provenance_aggregate (the
-- scalar-aggregation flag), so this query would fail outright ("function
-- provenance_aggregate(...) does not exist") if the upgrade left the old 4-arg
-- function.  count(col) skips NULL inputs (the NULL-skipping provenance_semimod)
-- but its empty group is the real value 0, so a scalar HAVING count(col)=0
-- includes the all-absent world.  Over {10, NULL} @ p=0.5: count(x)=0 holds
-- exactly when the non-NULL row 10 is absent (the NULL row is free, present or
-- not), so the probability is P(10 absent)=0.5 -- NOT 0.25 (which is what
-- dropping the empty world would give).  Exercises the 5-arg provenance_aggregate,
-- the NULL-skip semimod, and the count(col) value-aware HAVING enumeration.
CREATE TABLE upgrade_cnt (x int);
INSERT INTO upgrade_cnt VALUES (10), (NULL);
SELECT add_provenance('upgrade_cnt');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM upgrade_cnt; END $$;
CREATE TABLE upgrade_cnt_r AS
  SELECT round(probability_evaluate(provenance())::numeric, 4) AS p
  FROM upgrade_cnt HAVING count(x) = 0;
SELECT remove_provenance('upgrade_cnt_r');
SELECT p AS scalar_count_col_empty_world FROM upgrade_cnt_r;

-- 1.10.0 surface check: value-level conditioning (the | operator) and
-- event negation (the prefix ! operator), two headline additions.  Over
-- two independent rows a@p=0.3 and b@p=0.5: P(a | b) = P(a) = 0.3 and
-- P(a | !b) = P(a) = 0.3 by independence, and P(!b) = 1 - 0.5 = 0.5.  The
-- | builds a fresh gate of the new 'conditioned' enum value, so a correct
-- result also confirms the upgrade reset the constants cache for the new
-- gate types (otherwise create_gate raises "Invalid gate type") -- the
-- same reset that makes the 'mobius' value resolvable.
CREATE TABLE upgrade_cond (lbl text);
INSERT INTO upgrade_cond VALUES ('a'), ('b');
SELECT add_provenance('upgrade_cond');
DO $$ BEGIN
  PERFORM set_prob(provenance(), 0.3) FROM upgrade_cond WHERE lbl = 'a';
  PERFORM set_prob(provenance(), 0.5) FROM upgrade_cond WHERE lbl = 'b';
END $$;
SELECT round(probability_evaluate(
           (SELECT provenance() FROM upgrade_cond WHERE lbl='a')
           | (SELECT provenance() FROM upgrade_cond WHERE lbl='b'))::numeric, 4)
         AS p_a_given_b,
       round(probability_evaluate(
           (SELECT provenance() FROM upgrade_cond WHERE lbl='a')
           | (!(SELECT provenance() FROM upgrade_cond WHERE lbl='b')))::numeric, 4)
         AS p_a_given_not_b,
       get_gate_type(
           (SELECT provenance() FROM upgrade_cond WHERE lbl='a')
           | (SELECT provenance() FROM upgrade_cond WHERE lbl='b'))
         AS cond_gate_type,
       round(probability_evaluate(
           !(SELECT provenance() FROM upgrade_cond WHERE lbl='b'))::numeric, 4)
         AS p_not_b;

-- 1.11.0 surface check: maintained provenance mappings.  A mapping created
-- with maintained => true registers in the new provenance_mapping_registry
-- and is extended by provenance_guard on each genuine insert, so a row
-- inserted *after* the mapping shows up in it.  Exercises the whole chain the
-- upgrade installs: the new create_provenance_mapping signature, the registry
-- table, and the guard's append path (create_provenance_mapping_view, the old
-- view-based helper, is dropped by the same upgrade).
CREATE TABLE upgrade_maint (lbl text);
INSERT INTO upgrade_maint VALUES ('first');
SELECT add_provenance('upgrade_maint');
SELECT create_provenance_mapping('upgrade_maint_map', 'upgrade_maint', 'lbl',
                                 maintained => true);
INSERT INTO upgrade_maint (lbl) VALUES ('second');
SELECT string_agg(value, ',' ORDER BY value) AS maintained_mapping_values
  FROM upgrade_maint_map;

-- 1.11.0 surface check: the continuous / aggregate batch.  One exact call
-- per pillar the upgrade installs: a new distribution family (Beta
-- quantile, incomplete-beta bisection), the gmm constructor (exact mixture
-- moments), the empirical loader (analytic comparison against a constant),
-- an information-theoretic readout (uniform differential entropy = ln 4),
-- the RV statistic aggregates (Dirac rows: exact stddev_pop), and the
-- aggregate-carrier CASE with its conditional-on-defined moment.  All
-- analytic: rv_mc_samples = 0 proves no sampler fallback fires.
SET provsql.rv_mc_samples = 0;
SELECT round(quantile(beta(3, 7), 0.5)::numeric, 4)        AS beta_median,
       round(expected(provsql.gmm(ARRAY[0.5, 0.5], ARRAY[0.0, 10.0],
                                  ARRAY[1.0, 1.0]))::numeric, 4) AS gmm_mean,
       round(probability(provsql.empirical_samples(
               ARRAY[1.0, 2.0, 2.0, 3.0]) <= 2)::numeric, 4) AS ecdf_p,
       round(entropy(provsql.uniform(0, 4))::numeric, 4)    AS h_uniform;
CREATE TABLE upgrade_stat (v random_variable);
INSERT INTO upgrade_stat VALUES (provsql.as_random(15.0)),
                                (provsql.as_random(16.5));
SET provsql.rv_mc_samples = 10000;
SET provsql.monte_carlo_seed = 42;
SELECT expected(stddev_pop(v)) = 0.75 AS stddev_pop_exact FROM upgrade_stat;
SET provsql.rv_mc_samples = 0;
CREATE TABLE upgrade_case (g int, x numeric);
INSERT INTO upgrade_case VALUES (1, 10), (1, 100);
SELECT add_provenance('upgrade_case');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM upgrade_case; END $$;
CREATE TABLE upgrade_case_r AS
  SELECT g, CASE WHEN sum(x) >= 100 THEN sum(x) ELSE min(x) END AS pick
    FROM upgrade_case GROUP BY g;
SET provsql.active = off;
SELECT pick AS case_display,
       round(expected(pick)::numeric, 4) AS case_expected
  FROM upgrade_case_r;
SET provsql.active = on;
RESET provsql.rv_mc_samples;
RESET provsql.monte_carlo_seed;

-- 1.11.1: an empty aggregate group reports SQL NULL rather than an identity
-- element, and a lifted comparison keeps the join partner's annotation
-- instead of superseding the whole row token.  Both are deterministic.
CREATE TABLE upgrade_empty(v int, keep boolean);
INSERT INTO upgrade_empty VALUES (1, false), (2, false);
SELECT add_provenance('upgrade_empty');
SET provsql.active = off;   -- the empty group exercises the FFUNC alone
SELECT sum(as_random(v)) IS NULL     AS empty_sum_null,
       provsql.product(as_random(v)) IS NULL AS empty_product_null
  FROM upgrade_empty WHERE keep;
SET provsql.active = on;

CREATE TABLE upgrade_sup_r(g int, v int);
INSERT INTO upgrade_sup_r VALUES (1,10),(1,20),(2,5);
CREATE TABLE upgrade_sup_s(g int, w int);
INSERT INTO upgrade_sup_s VALUES (1,100),(2,200);
SELECT add_provenance('upgrade_sup_r');
SELECT add_provenance('upgrade_sup_s');
DO $$ BEGIN
  PERFORM set_prob(provenance(), 0.5) FROM upgrade_sup_r;
  PERFORM set_prob(provenance(), 0.4) FROM upgrade_sup_s;
END $$;
CREATE TABLE upgrade_sup AS
  SELECT x.g AS g, round(probability_evaluate(provenance())::numeric, 4) AS p
    FROM (SELECT g, count(*) AS c FROM upgrade_sup_r GROUP BY g) x, upgrade_sup_s
   WHERE x.g = upgrade_sup_s.g AND x.c >= 2;
SELECT remove_provenance('upgrade_sup');
-- g=1: P(both rows) * 0.4 = 0.25 * 0.4 = 0.1; g=2 cannot reach 2 rows.
SELECT g, p AS join_partner_kept FROM upgrade_sup ORDER BY g;

-- 1.12.0 surface check: the three function bodies this upgrade replaces.
--   * assume_boolean stamps PROVSQL_ROUTE_SQ_REWRITE (1) on the wrapper it
--     mints, which is what lets the probability dispatcher report the
--     safe-query rewrite as 'sq-rewrite' rather than the generic
--     'independent'.  The 1.11.1 body left the tag at 0.
--   * sr_formula's mapping argument is optional, so the measure carriers
--     that have no leaf mapping at all (here a random-variable leaf) can be
--     rendered; and it is no longer STRICT, so a NULL token is NULL rather
--     than a short-circuit before the default can apply.
--   * remove_provenance on a table that never had provenance is a
--     NOTICE-and-no-op, matching add_provenance since 1.9.0.
SELECT (get_infos(assume_boolean(gate_one()))).info1 AS assume_boolean_route_tag;
SELECT sr_formula(provsql.normal(2, 1)::uuid) AS formula_no_mapping,
       sr_formula(NULL::uuid) IS NULL          AS formula_null_token;
CREATE TABLE upgrade_untracked (x int);
SELECT remove_provenance('upgrade_untracked');

-- 1.13.0 surface check: the transactional store.
--   * provsql.table_info is a heap table now, so the upgrade must have
--     created it and add_provenance must have written the relation's kind
--     into it -- the whole point of the move.
--   * a probability is written once, and a rolled-back write is cleared;
--     replace_input is how one changes.
--   * check_store() reports a store that adds up.
CREATE TABLE upgrade_tx (name text);
INSERT INTO upgrade_tx VALUES ('alice'), ('bob');
SELECT add_provenance('upgrade_tx');
SELECT (get_table_info('upgrade_tx'::regclass::oid)).kind AS upgraded_table_info_kind;
BEGIN;
DO $$ BEGIN PERFORM set_prob(provenance(), 0.25) FROM upgrade_tx; END $$;
ROLLBACK;
SET provsql.active = off;
SELECT bool_and(NOT probability_is_set(provsql)) AS rolled_back_write_cleared
  FROM upgrade_tx;
SET provsql.active = on;
DO $$ BEGIN PERFORM set_prob(provenance(), 0.25) FROM upgrade_tx; END $$;
UPDATE upgrade_tx SET provsql = provsql.replace_input(provsql, 0.75);
SET provsql.active = off;
SELECT bool_and(get_prob(provsql) = 0.75) AS replaced_after_upgrade FROM upgrade_tx;
SET provsql.active = on;
SELECT dangling_indices, unreferenced, bad_wires, bad_extra FROM check_store();
DROP TABLE upgrade_tx;

-- 1.13.1 surface check: sr_formula_rows, the formula as rows, exists.
SELECT name, formula FROM sr_formula_rows(gate_one());

-- 1.14.0 surface check: the cache of compiled d-DNNFs, keyed by the
-- canonical form of a circuit.  The lineages of two different pairs of
-- tuples have the same form, so with the cache forced on for a method
-- called by name, the second evaluation is a hit.
SELECT prob_cache_reset();
SET provsql.prob_cache = on;
SET provsql.idp_fold = off;
CREATE TABLE upgrade_cache_in (name text, p float8);
INSERT INTO upgrade_cache_in VALUES
  ('alice', 0.5), ('bob', 0.4), ('carol', 0.2), ('dave', 0.25);
SELECT add_provenance('upgrade_cache_in');
DO $$ BEGIN PERFORM set_prob(provenance(), p) FROM upgrade_cache_in; END $$;
CREATE TABLE upgrade_cache AS
  SELECT 'ab' AS k, provenance() AS lin
    FROM (SELECT DISTINCT 1 FROM upgrade_cache_in WHERE name IN ('alice','bob')) t
  UNION ALL
  SELECT 'cd', provenance()
    FROM (SELECT DISTINCT 1 FROM upgrade_cache_in WHERE name IN ('carol','dave')) t;
SELECT remove_provenance('upgrade_cache');
SELECT k, circuit_canonical_form(lin) AS kappa FROM upgrade_cache ORDER BY k;
SELECT k, round(probability_evaluate(lin, 'tree-decomposition')::numeric, 4) AS p
  FROM upgrade_cache ORDER BY k;
SELECT prob_cache_stats()->>'hits' AS cache_hits,
       prob_cache_stats()->>'misses' AS cache_misses;
RESET provsql.prob_cache;
RESET provsql.idp_fold;

-- 1.14.1 surface check: gate_novalue exists, add_provenance analyzes the
-- column it adds, and no function calls the generator of uuid-ossp where
-- gen_random_uuid() is built in, or gen_random_uuid() where it is not.
CREATE TABLE upgrade_novalue AS SELECT 1 AS g;
SELECT add_provenance('upgrade_novalue');
SELECT count(*) AS provsql_stats FROM pg_stats
 WHERE tablename = 'upgrade_novalue' AND attname = 'provsql';
SELECT gate_novalue() AS novalue;
SELECT count(*) AS wrong_generator_calls
  FROM pg_proc p JOIN pg_namespace n ON p.pronamespace = n.oid
 WHERE n.nspname = 'provsql' AND prosrc LIKE
   CASE WHEN current_setting('server_version_num')::int >= 130000
        THEN '%public.uuid_generate_v4()%'
        ELSE '%pg_catalog.gen_random_uuid()%' END;
DROP TABLE upgrade_novalue;

SET client_min_messages = WARNING;
DROP TABLE upgrade_untracked,
           upgrade_empty, upgrade_sup_r, upgrade_sup_s, upgrade_sup,
           upgrade_result, upgrade_smoke_map, upgrade_smoke,
           upgrade_smoke_right, upgrade_safe_q, upgrade_kc,
           upgrade_cnt, upgrade_cnt_r, upgrade_cond,
           upgrade_maint, upgrade_maint_map,
           upgrade_stat, upgrade_case, upgrade_case_r,
           upgrade_cache, upgrade_cache_in;
RESET client_min_messages;

\else

\echo extension_upgrade: skipped on PostgreSQL < 12 (ALTER TYPE ADD VALUE restriction)

\endif
