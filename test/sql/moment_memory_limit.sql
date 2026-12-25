\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- A moment whose exact computation reaches provsql.max_memory raises an
-- error: it is not replaced with a Monte Carlo estimate.  The event below is a
-- monotone DNF whose probability takes far too long to compute exactly, so the
-- limit is always reached (the statement_timeout only guards the test).

CREATE TABLE mml_a AS SELECT i AS id FROM generate_series(1,45) i;
CREATE TABLE mml_b AS SELECT i AS id FROM generate_series(1,45) i;
CREATE TABLE mml_c AS SELECT i AS id FROM generate_series(1,45) i;
SELECT add_provenance('mml_a');
SELECT add_provenance('mml_b');
SELECT add_provenance('mml_c');
DO $$ BEGIN
  PERFORM set_prob(provenance(), 0.3) FROM mml_a;
  PERFORM set_prob(provenance(), 0.3) FROM mml_b;
  PERFORM set_prob(provenance(), 0.3) FROM mml_c;
END $$;

CREATE TABLE mml_event AS
  SELECT DISTINCT 1 AS one
  FROM mml_a a, mml_b b, mml_c c
  WHERE (a.id*7 + b.id*b.id*3 + c.id*11) % 17 = 0 AND (a.id*b.id + c.id) % 5 = 1;

-- No knowledge compiler, whatever the host.
BEGIN;
DO $$ BEGIN PERFORM set_tool_enabled(name, false) FROM tools; END $$;
SET LOCAL provsql.max_memory = '2MB';
SET LOCAL statement_timeout = '60s';
DO $$
DECLARE r double precision;
BEGIN
  SELECT expected(mixture(provenance(), normal(1000,1), normal(0,1)))
    INTO r FROM mml_event;
  RAISE EXCEPTION 'expected the memory limit, got %', r;
EXCEPTION
  WHEN query_canceled THEN
    RAISE EXCEPTION 'expected the memory limit, got the statement_timeout';
  WHEN program_limit_exceeded THEN
    RAISE NOTICE 'stopped by provsql.max_memory';
END $$;
-- What that evaluation used is available again to the next one, even within the
-- same statement.
SET LOCAL provsql.max_memory = '100MB';
DO $$
DECLARE r double precision;
BEGIN
  BEGIN
    SELECT probability_evaluate(provenance(), 'd-tree') INTO r FROM mml_event;
  EXCEPTION WHEN program_limit_exceeded THEN
    RAISE NOTICE 'stopped by provsql.max_memory';
  END;
  SELECT probability_evaluate(provenance()) INTO r FROM mml_a WHERE id = 1;
  RAISE NOTICE 'p = %', r;
END $$;
ROLLBACK;

DROP TABLE mml_event;
DROP TABLE mml_a;
DROP TABLE mml_b;
DROP TABLE mml_c;
