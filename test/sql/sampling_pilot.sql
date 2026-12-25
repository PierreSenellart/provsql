\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- A relative approximation of a circuit too hard for the exact methods, whose
-- probability is not small, goes to the stopping rule without a long detour:
-- a pilot sample shows that it is cheap.
SET provsql.monte_carlo_seed = 1;

CREATE TABLE spi_tuple AS SELECT i AS id FROM generate_series(0,29) i;
SELECT add_provenance('spi_tuple');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM spi_tuple; END $$;
CREATE TABLE spi_block AS SELECT 1 AS k, i AS id FROM generate_series(1,40) i;
SELECT repair_key('spi_block', 'k');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.025) FROM spi_block; END $$;

-- Each alternative is joined with 29 of the 30 tuples: P = 1 - 0.5^29
CREATE TABLE spi_result AS SELECT DISTINCT 1 AS one
  FROM spi_tuple t JOIN spi_block b ON b.id % 30 <> t.id;

-- No knowledge compiler, whatever the host.  The evaluation takes milliseconds;
-- it took over 30 s when the stopping rule was priced for a rare event.
BEGIN;
DO $$ BEGIN PERFORM set_tool_enabled(name, false) FROM tools; END $$;
SET LOCAL statement_timeout = '10s';
SET LOCAL provsql.last_eval_method = '';
DO $$
DECLARE r double precision;
BEGIN
  SELECT probability_evaluate(provenance(), 'relative', 'epsilon=0.05,delta=0.01')
    INTO r FROM spi_result;
  RAISE NOTICE 'within 5%%: %, method = %', abs(r - 1) <= 0.05,
    current_setting('provsql.last_eval_method');
END $$;
ROLLBACK;

DROP TABLE spi_result;
DROP TABLE spi_block;
DROP TABLE spi_tuple;
RESET provsql.monte_carlo_seed;
