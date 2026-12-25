\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- 'd-tree' branches on a whole repair_key block at once.  Each value is
-- compared with that of 'possible-worlds', which enumerates the blocks.

CREATE TABLE dtm_w AS SELECT i FROM generate_series(1,5) i;
CREATE TABLE dtm_b AS
  SELECT j, a FROM generate_series(1,4) j, generate_series(1,6) a;
SELECT add_provenance('dtm_w');
SELECT repair_key('dtm_b', 'j');
-- Blocks 1 and 2 always have an alternative; the others, with probability 0.6.
-- Alternative 6 of block 2 is impossible.
DO $$ BEGIN
  PERFORM set_prob(provenance(), 0.1 + 0.15 * i) FROM dtm_w;
  PERFORM set_prob(provenance(), CASE WHEN j = 1 THEN a / 21.
    WHEN j = 2 THEN (6 - a) / 15. ELSE 0.1 END) FROM dtm_b;
END $$;

-- DNFs: tuples with blocks, blocks with blocks, and clauses that need two
-- alternatives of the same block, which are false.
CREATE TABLE dtm_q AS SELECT * FROM (
  SELECT DISTINCT 1 AS id FROM dtm_w, dtm_b WHERE (i * a + j) % 3 = 0
  UNION ALL
  SELECT DISTINCT 2 FROM dtm_b x, dtm_b y WHERE y.j = x.j + 1 AND x.a = y.a
  UNION ALL
  SELECT DISTINCT 3 FROM dtm_b x, dtm_b y WHERE x.j <= y.j AND (x.a + y.a) % 4 = 1
  UNION ALL
  SELECT DISTINCT 4 FROM dtm_b x, dtm_b y WHERE x.j = y.j AND x.a < y.a
) t;
-- Not DNFs.
INSERT INTO dtm_q
  SELECT DISTINCT 5 FROM dtm_w, dtm_b WHERE i = a
  EXCEPT SELECT 5 FROM dtm_b x, dtm_b y WHERE x.j < y.j AND x.a = y.a;
INSERT INTO dtm_q
  SELECT DISTINCT 6 FROM dtm_b WHERE a <= 3
  EXCEPT SELECT 6 FROM dtm_b, dtm_w WHERE a = i + 1;

CREATE TABLE dtm_result AS
  SELECT id, probability_evaluate(provenance(), 'possible-worlds') AS pw,
         probability_evaluate(provenance(), 'd-tree') AS dt,
         probability_evaluate(provenance(), 'd-tree', 'epsilon=0.02') AS ap
  FROM dtm_q;
SELECT remove_provenance('dtm_result');
SELECT id, round(pw::numeric, 6) AS p, abs(dt - pw) < 1e-9 AS exact,
       abs(ap - pw) <= 0.02 AS within
FROM dtm_result ORDER BY id;
DROP TABLE dtm_result;

-- Two blocks of 60 alternatives, and 12 tuples: one branch per alternative is
-- enough.  This was out of reach once the blocks were rewritten to independent
-- Booleans.  Whatever the alternatives taken, the result needs exactly one tuple,
-- of probability 0.5.
CREATE TABLE dtm_big AS
  SELECT j, a FROM generate_series(1,2) j, generate_series(1,60) a;
CREATE TABLE dtm_t AS SELECT i FROM generate_series(0,11) i;
SELECT repair_key('dtm_big', 'j');
SELECT add_provenance('dtm_t');
DO $$ BEGIN
  PERFORM set_prob(provenance(), 1./60) FROM dtm_big;
  PERFORM set_prob(provenance(), 0.5) FROM dtm_t;
END $$;
CREATE TABLE dtm_q2 AS
  SELECT DISTINCT 1 AS one FROM dtm_big x, dtm_big y, dtm_t
  WHERE x.j = 1 AND y.j = 2 AND (x.a + y.a) % 12 = i;
SET provsql.dtree_max_subproblems = 5000;
CREATE TABLE dtm_result AS
  SELECT round(probability_evaluate(provenance(), 'd-tree')::numeric, 6) AS p
  FROM dtm_q2;
SELECT remove_provenance('dtm_result');
SELECT p FROM dtm_result;
RESET provsql.dtree_max_subproblems;

-- The chooser knows this circuit for a DNF.  No knowledge compiler, whatever the
-- host: one could answer within the time it is given.
BEGIN;
DO $$ BEGIN PERFORM set_tool_enabled(name, false) FROM tools; END $$;
SET LOCAL provsql.prob_cache = off;
SET LOCAL provsql.last_eval_method = '';
DO $$
DECLARE r double precision;
BEGIN
  SELECT probability_evaluate(provenance()) INTO r FROM dtm_q2;
  RAISE NOTICE 'p = %, method = %', round(r::numeric, 6),
    current_setting('provsql.last_eval_method');
END $$;
ROLLBACK;

DROP TABLE dtm_result, dtm_q2, dtm_t, dtm_big, dtm_q, dtm_b, dtm_w;
