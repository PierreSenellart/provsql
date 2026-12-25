\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- A relative approximation of a circuit too hard for the exact methods, whose
-- probability is not small, goes to the stopping rule without a long detour:
-- a pilot sample shows that it is cheap.
SET provsql.monte_carlo_seed = 1;

CREATE TABLE spi_tuple AS SELECT i AS id FROM generate_series(1,24) i;
SELECT add_provenance('spi_tuple');
DO $$ BEGIN
  PERFORM set_prob(provenance(), CASE WHEN id < 6 THEN 0.5 ELSE 0.1 END)
  FROM spi_tuple;
END $$;
CREATE TABLE spi_block AS
  SELECT k, i AS id FROM generate_series(1,24) k, generate_series(1,4) i;
SELECT repair_key('spi_block', 'k');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.05) FROM spi_block; END $$;

-- P is about 0.464
CREATE TABLE spi_result AS
  SELECT DISTINCT 1 AS one FROM spi_tuple WHERE id < 6
EXCEPT
  SELECT 1 FROM spi_tuple t JOIN spi_block b
    ON (b.k * 7 + t.id * 3 + b.id) % 10 = 0 AND t.id > 5;

-- No knowledge compiler, whatever the host.  The evaluation takes a fraction of
-- a second.
BEGIN;
DO $$ BEGIN PERFORM set_tool_enabled(name, false) FROM tools; END $$;
SET LOCAL statement_timeout = '10s';
SET LOCAL provsql.last_eval_method = '';
DO $$
DECLARE r double precision;
BEGIN
  SELECT probability_evaluate(provenance(), 'relative', 'epsilon=0.05,delta=0.01')
    INTO r FROM spi_result;
  RAISE NOTICE 'within 5%%: %, method = %', abs(r - 0.464) <= 0.05 * 0.464,
    current_setting('provsql.last_eval_method');
END $$;
ROLLBACK;

DROP TABLE spi_result;
DROP TABLE spi_block;
DROP TABLE spi_tuple;
RESET provsql.monte_carlo_seed;
