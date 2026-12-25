\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- 'stopping-rule' draws repair_key blocks: at most one alternative of a block
-- holds in a world, and none with the probability they leave.
SET provsql.monte_carlo_seed = 42;

CREATE TABLE srm_block(k int, id int, p float);
INSERT INTO srm_block VALUES
  (1,1,0.2), (1,2,0.3), (1,3,0.5),  -- sums to 1
  (2,1,0.1), (2,2,0.3);             -- sums to 0.4
SELECT repair_key('srm_block', 'k');
DO $$ BEGIN PERFORM set_prob(provenance(), p) FROM srm_block; END $$;

CREATE TABLE srm_tuple AS SELECT i AS id FROM generate_series(1,3) i;
SELECT add_provenance('srm_tuple');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM srm_tuple; END $$;

CREATE TABLE srm_estimate(test text, exact float, estimate float);

CREATE FUNCTION srm_check(test text, exact float, token uuid)
RETURNS void LANGUAGE sql AS $$
  INSERT INTO srm_estimate VALUES (test, exact,
    probability_evaluate(token, 'stopping-rule', 'epsilon=0.03,delta=0.0001'));
$$;

CREATE FUNCTION srm_alt(k_ int, id_ int) RETURNS uuid LANGUAGE plpgsql AS $$
DECLARE t uuid;
BEGIN
  SELECT provenance() INTO t FROM srm_block WHERE k = k_ AND id = id_;
  RETURN t;
END $$;

DO $$
DECLARE g random_variable;
BEGIN
  PERFORM srm_check('one alternative', 0.3, srm_alt(1,2));
  -- Exclusive, hence the sum; independent alternatives would give 0.44
  PERFORM srm_check('or in a block', 0.5,
                    provenance_plus(ARRAY[srm_alt(1,1), srm_alt(1,2)]));
  PERFORM srm_check('no alternative', 0.6,
    provenance_not(provenance_plus(ARRAY[srm_alt(2,1), srm_alt(2,2)])));
  PERFORM srm_check('two blocks', 0.15,
                    provenance_times(srm_alt(1,3), srm_alt(2,2)));

  -- A continuous variable and a block in the same event
  g := normal(0,1);
  PERFORM srm_check('with a random variable', 0.25,
                    provenance_times(srm_alt(1,3), rv_cmp_gt(g, 0::random_variable)));
END $$;

-- A categorical variable and its own alternatives share one draw, whichever is
-- read first: P(X = 2 and X + Z > 1.5) with Z almost 0 is 0.3, not 0.24.  The
-- hybrid evaluator is off, so that the sampler draws them both.
SET provsql.hybrid_evaluation = off;
DO $$
DECLARE x random_variable; m uuid; n uuid;
BEGIN
  x := categorical(ARRAY[0.2,0.3,0.5], ARRAY[1,2,3]);
  m := (get_children(x::uuid))[3];
  n := rv_cmp_gt(x + normal(0,0.0001), 1.5::random_variable);
  PERFORM srm_check('categorical, alternative first', 0.3, provenance_times(m, n));
  PERFORM srm_check('categorical, variable first', 0.3, provenance_times(n, m));
END $$;
RESET provsql.hybrid_evaluation;

-- Join with ordinary tuples: P = 0.5
CREATE TABLE srm_join AS SELECT DISTINCT 1 AS one
  FROM srm_block b JOIN srm_tuple t ON b.k = 1 AND b.id = t.id;
DO $$ BEGIN PERFORM srm_check('join', 0.5, provenance()) FROM srm_join; END $$;

SELECT test, exact, abs(estimate - exact) <= 0.03 * exact AS ok
FROM srm_estimate ORDER BY test;

DROP FUNCTION srm_check(text, float, uuid);
DROP FUNCTION srm_alt(int, int);
DROP TABLE srm_estimate, srm_join, srm_tuple;
DROP TABLE srm_block;
RESET provsql.monte_carlo_seed;
