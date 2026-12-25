\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- 'possible-worlds' enumerates repair_key blocks alternative by alternative:
-- a block of k alternatives counts for k worlds (k+1 if their probabilities
-- do not sum to 1), not for the 2^(k-1) of its rewriting into independent
-- inputs.

CREATE TABLE pwrk_witness AS SELECT i AS id FROM generate_series(1,4) i;
SELECT add_provenance('pwrk_witness');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM pwrk_witness; END $$;

CREATE TABLE pwrk_block(k int, id int, p float);
INSERT INTO pwrk_block
  SELECT 1, i, 0.0125 FROM generate_series(1,80) i UNION ALL -- sums to 1
  SELECT 2, i, 0.01   FROM generate_series(1,80) i UNION ALL -- sums to 0.8
  SELECT 3, i, 0.25   FROM generate_series(1,4) i;
SELECT repair_key('pwrk_block', 'k');
DO $$ BEGIN PERFORM set_prob(provenance(), p) FROM pwrk_block; END $$;

CREATE TABLE pwrk_prob(test text, method text, p numeric, used text);

CREATE FUNCTION pwrk_check(test text, token uuid, methods text[])
RETURNS void LANGUAGE plpgsql AS $$
DECLARE m text; r double precision;
BEGIN
  FOREACH m IN ARRAY methods LOOP
    SET LOCAL provsql.last_eval_method = '';
    r := CASE WHEN m = 'default' THEN probability_evaluate(token)
              ELSE probability_evaluate(token, m) END;
    INSERT INTO pwrk_prob VALUES (test, m, round(r::numeric, 6),
      CASE WHEN m = 'default'
           THEN current_setting('provsql.last_eval_method') END);
  END LOOP;
END $$;

-- Each alternative is joined with 3 of the 4 witnesses: too wide for
-- tree-decomposition, but only 80 * 2^4 worlds.
CREATE TABLE pwrk_full AS SELECT DISTINCT 1 AS one
  FROM pwrk_witness w JOIN pwrk_block b ON b.k = 1 AND b.id % 4 <> w.id - 1;
-- P = 1 - 0.5^3 = 0.875
DO $$ BEGIN PERFORM pwrk_check('sum = 1', provenance(), '{default,possible-worlds}')
FROM pwrk_full; END $$;

-- Remaining probability mass. P = 0.8 * 0.875 = 0.7
CREATE TABLE pwrk_partial AS SELECT DISTINCT 1 AS one
  FROM pwrk_witness w JOIN pwrk_block b ON b.k = 2 AND b.id % 4 <> w.id - 1;
DO $$ BEGIN PERFORM pwrk_check('sum < 1', provenance(), '{default,possible-worlds}')
FROM pwrk_partial; END $$;

-- Only half of the alternatives are reachable. P = 0.5 * 0.875 = 0.4375
CREATE TABLE pwrk_reach AS SELECT DISTINCT 1 AS one
  FROM pwrk_witness w JOIN pwrk_block b
    ON b.k = 1 AND b.id <= 40 AND b.id % 4 <> w.id - 1;
DO $$ BEGIN PERFORM pwrk_check('unreachable alternatives', provenance(),
                  '{default,possible-worlds}')
FROM pwrk_reach; END $$;

-- Two blocks that must agree. P = 4 * 0.25 * 0.0125 = 0.0125
CREATE TABLE pwrk_two AS SELECT DISTINCT 1 AS one
  FROM pwrk_block a JOIN pwrk_block b ON a.k = 1 AND b.k = 3 AND a.id = b.id;
DO $$ BEGIN PERFORM pwrk_check('two blocks', provenance(),
                  '{default,possible-worlds,tree-decomposition,d-tree}')
FROM pwrk_two; END $$;

-- Negation. P = 1 - 0.7 = 0.3
DO $$ BEGIN PERFORM pwrk_check('negation', provenance_not(provenance()),
                  '{default,possible-worlds}')
FROM pwrk_partial; END $$;

SELECT test, method, p FROM pwrk_prob ORDER BY test, method;
-- What makes the chooser pick it is the number of worlds.
SELECT test, used FROM pwrk_prob
WHERE method = 'default' AND test LIKE 'sum%' ORDER BY test;

DROP FUNCTION pwrk_check(text, uuid, text[]);
DROP TABLE pwrk_prob, pwrk_full, pwrk_partial, pwrk_reach, pwrk_two;
DROP TABLE pwrk_block;
DROP TABLE pwrk_witness;
