\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- Comparisons of one categorical variable, or of one mixture of constants, are
-- correlated: they must not be evaluated as independent events, whatever the
-- way the variable is used (scaled, shifted, with other variables, through its
-- own alternatives) and the method.
SET provsql.monte_carlo_seed = 1;

CREATE TABLE cc_event(event text, exact float, token uuid);
CREATE TABLE cc_coin AS SELECT 1 AS i;
SELECT add_provenance('cc_coin');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.3) FROM cc_coin; END $$;

DO $$
DECLARE
  x random_variable := categorical(ARRAY[0.2,0.3,0.5], ARRAY[1,2,3]);
  y random_variable := categorical(ARRAY[0.5,0.5], ARRAY[1,2]);
  z random_variable := normal(0, 0.0001);
  p uuid;
  m random_variable;
BEGIN
  SELECT provenance() INTO p FROM cc_coin;
  m := mixture(p, as_random(1), as_random(2));
 INSERT INTO cc_event VALUES
 ('x>1.5 & x<2.5',.3,provenance_times(rv_cmp_gt(x,1.5::random_variable),rv_cmp_lt(x,2.5::random_variable))),
 ('x>1.5 | x<2.5',1,provenance_plus(ARRAY[rv_cmp_gt(x,1.5::random_variable),rv_cmp_lt(x,2.5::random_variable)])),
 ('x=2 & x<>2',0,provenance_times(rv_cmp_eq(x,2::random_variable),rv_cmp_ne(x,2::random_variable))),
 ('x=2 & x=3',0,provenance_times(rv_cmp_eq(x,2::random_variable),rv_cmp_eq(x,3::random_variable))),
 ('2x>3 & x<2.5',.3,provenance_times(rv_cmp_gt(x*2::random_variable,3::random_variable),rv_cmp_lt(x,2.5::random_variable))),
 ('x+1>2.5 & 2x<5',.3,provenance_times(rv_cmp_gt(x+1::random_variable,2.5::random_variable),rv_cmp_lt(x*2::random_variable,5::random_variable))),
 ('x+z>1.5 & x<2.5',.3,provenance_times(rv_cmp_gt(x+z,1.5::random_variable),rv_cmp_lt(x,2.5::random_variable))),
 ('x*x>2 & x<2.5',.3,provenance_times(rv_cmp_gt(x*x,2::random_variable),rv_cmp_lt(x,2.5::random_variable))),
 ('x>y & x<2.5 (.15)',.15,provenance_times(rv_cmp_gt(x,y),rv_cmp_lt(x,2.5::random_variable))),
 ('mix>1.5 & mix<1.7',0,provenance_times(rv_cmp_gt(m,1.5::random_variable),rv_cmp_lt(m,1.7::random_variable))),
 ('mix>1.5 & mix>1.2',.7,provenance_times(rv_cmp_gt(m,1.5::random_variable),rv_cmp_gt(m,1.2::random_variable))),
 ('mix+z>1.5 & mix>1.2',.7,provenance_times(rv_cmp_gt(m+z,1.5::random_variable),rv_cmp_gt(m,1.2::random_variable))),
 ('mix>1.5 & coin',0,provenance_times(rv_cmp_gt(m,1.5::random_variable),p)),
 ('alt2 & x<2.5',.3,provenance_times((get_children(x::uuid))[3],rv_cmp_lt(x,2.5::random_variable))),
 ('alt2 & x+z<2.5',.3,provenance_times((get_children(x::uuid))[3],rv_cmp_lt(x+z,2.5::random_variable))),
 ('alt2 & 2x<5',.3,provenance_times((get_children(x::uuid))[3],rv_cmp_lt(x*2::random_variable,5::random_variable))),
 ('mix=1 & coin',.3,provenance_times(rv_cmp_eq(m,1::random_variable),p)),
 ('mix=1 & mix=2',0,provenance_times(rv_cmp_eq(m,1::random_variable),rv_cmp_eq(m,2::random_variable))),
 ('mix=1 alone',.3,rv_cmp_eq(m,1::random_variable)),
 ('x=y & x<2.5 (.25)',.25,provenance_times(rv_cmp_eq(x,y),rv_cmp_lt(x,2.5::random_variable))),
 ('x=y & y=1 (.1)',.1,provenance_times(rv_cmp_eq(x,y),rv_cmp_eq(y,1::random_variable))),
 ('2x=4 & x=2',.3,provenance_times(rv_cmp_eq(x*2::random_variable,4::random_variable),rv_cmp_eq(x,2::random_variable))),
 ('m1,m2 share coin',0,provenance_times(rv_cmp_gt(m,1.5::random_variable),rv_cmp_lt(mixture(p,as_random(5),as_random(6)),5.5::random_variable))),
 ('m+z & m2+z, coin',0,provenance_times(rv_cmp_gt(m+z,1.5::random_variable),rv_cmp_lt(mixture(p,as_random(5),as_random(6))+normal(0,0.0001),5.5::random_variable))),
 ('x+z>1.5 & 2x+z<5',.3,provenance_times(rv_cmp_gt(x+z,1.5::random_variable),rv_cmp_lt(x*2::random_variable+normal(0,0.0001),5::random_variable))),
 ('x+z>1.5&2x<5&alt2',.3,provenance_times(rv_cmp_gt(x+z,1.5::random_variable),rv_cmp_lt(x*2::random_variable,5::random_variable),(get_children(x::uuid))[3])),
 ('x=x2 indep (.38)',.38,rv_cmp_eq(x,categorical(ARRAY[0.2,0.3,0.5], ARRAY[1,2,3]))),
 ('x>1.5 alone',.8,rv_cmp_gt(x,1.5::random_variable)),
 ('1.5<x alone',.8,rv_cmp_lt(1.5::random_variable,x)),
 ('-x>-2.5 & x>1.5',.3,provenance_times(rv_cmp_gt(x*(-1)::random_variable,(-2.5)::random_variable),rv_cmp_gt(x,1.5::random_variable))),
 ('not(x>1.5)&x<1.7',.2,provenance_times(provenance_not(rv_cmp_gt(x,1.5::random_variable)),rv_cmp_lt(x,1.7::random_variable))),
 ('x>5',0,rv_cmp_gt(x,5::random_variable)),
 ('x>2.5 | x>1.5 (.625)',.625,(rv_cmp_gt(x,2.5::random_variable) | rv_cmp_gt(x,1.5::random_variable)));
END $$;

-- Exact answers, without sampling
SELECT event, round(probability_evaluate(token)::numeric, 6) AS p
FROM cc_event
WHERE event IN ('x>1.5 & x<2.5', 'x>1.5 | x<2.5', 'x=2 & x=3', 'x=2 & x<>2',
                '2x>3 & x<2.5', '2x=4 & x=2', 'alt2 & 2x<5', 'mix=1 alone')
ORDER BY event COLLATE "C";

CREATE FUNCTION cc_wrong() RETURNS TABLE(event text, method text)
LANGUAGE sql AS $$
  SELECT event, method
  FROM cc_event, (VALUES ('default', NULL), ('monte-carlo', '40000'),
                         ('stopping-rule', 'epsilon=0.02,delta=0.01')) v(method, args)
  -- An impossible event would use up the budget of the stopping rule
  WHERE CASE WHEN method = 'stopping-rule' AND exact = 0 THEN false
        ELSE abs(probability_evaluate(token, method, args) - exact) > 0.02 END;
$$;

-- No wrong answer, with any method, with the comparisons grouped beforehand or
-- not
SELECT * FROM cc_wrong();
SET provsql.hybrid_evaluation = off;
SELECT * FROM cc_wrong();
RESET provsql.hybrid_evaluation;

-- In a query, and in the condition of a moment
CREATE TABLE cc_var AS SELECT categorical(ARRAY[0.2,0.3,0.5], ARRAY[1,2,3]) AS x;
SELECT add_provenance('cc_var');
CREATE TABLE cc_result AS SELECT 1 AS one FROM cc_var WHERE x > 1.5 AND x < 2.5;
DO $$
DECLARE r float;
BEGIN
  SELECT probability_evaluate(provenance()) INTO r FROM cc_result;
  RAISE NOTICE 'query: %', round(r::numeric, 6);
  SELECT expected(x | (x > 1.5 AND x < 2.5)) INTO r FROM cc_var;
  RAISE NOTICE 'moment: %', round(r::numeric, 6);
END $$;

DROP FUNCTION cc_wrong();
DROP TABLE cc_result, cc_var, cc_event;
DROP TABLE cc_coin;
RESET provsql.monte_carlo_seed;
