\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- An exact request on a circuit that is not a DNF, too wide for
-- 'tree-decomposition' and with too many worlds for 'possible-worlds', runs
-- 'd-tree' as a last resort when there is no knowledge compiler.

CREATE TABLE dlr_a AS SELECT i AS id FROM generate_series(1,18) i;
CREATE TABLE dlr_b AS SELECT i AS id FROM generate_series(1,18) i;
SELECT add_provenance('dlr_a');
SELECT add_provenance('dlr_b');
DO $$ BEGIN
  PERFORM set_prob(provenance(), 0.3) FROM dlr_a;
  PERFORM set_prob(provenance(), 0.3) FROM dlr_b;
END $$;

CREATE TABLE dlr_result AS
  SELECT 1 AS one FROM dlr_a WHERE id = 1
EXCEPT
  SELECT 1 FROM dlr_a a JOIN dlr_b b ON (b.id*7 + a.id*3) % 5 < 2;


-- The compilers are disabled within the transaction only, so that this test
-- does not depend on the host, nor affects those running in parallel.
BEGIN;
DO $$ BEGIN PERFORM set_tool_enabled(name, false) FROM tools; END $$;
SET LOCAL provsql.last_eval_method = '';
DO $$
DECLARE r double precision;
BEGIN
  SELECT probability_evaluate(provenance()) INTO r FROM dlr_result;
  RAISE NOTICE 'p = %, method = %', round(r::numeric, 6),
    current_setting('provsql.last_eval_method');
END $$;

-- The moments of random variables have another fallback, sampling, which has
-- the priority: the probability is then a multiple of 1/1000.
SET LOCAL provsql.monte_carlo_seed = 1;
SET LOCAL provsql.rv_mc_samples = 1000;
DO $$
DECLARE m double precision;
BEGIN
  SELECT expected(mixture(provenance(), as_random(1000), as_random(0)))
    INTO m FROM dlr_result;
  RAISE NOTICE 'sampled: %', abs(m - round(m)) < 1e-6;
END $$;
ROLLBACK;

DROP TABLE dlr_result;
DROP TABLE dlr_a;
DROP TABLE dlr_b;
