\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- Comparisons of one continuous variable are correlated events, in the
-- selector of a mixture too, and a mixture whose selector reads the same
-- variable as its branches is not the average of their moments.
SET provsql.monte_carlo_seed = 1;

CREATE TABLE cco AS
  SELECT normal(0,1) AS x, normal(0,1) AS y,
         0::random_variable AS zero, 1::random_variable AS one,
         2::random_variable AS two;

-- P(1 < x < 2), exactly: without sampling
SET provsql.rv_mc_samples = 0;
SELECT round(expected(mixture(provenance_times(rv_cmp_gt(x,one), rv_cmp_lt(x,two)),
                              as_random(1000), as_random(0)))::numeric, 3) AS selector
FROM cco;
RESET provsql.rv_mc_samples;

-- The same without the hybrid evaluator: sampled
SET provsql.hybrid_evaluation = off;
SELECT method,
       abs(probability_evaluate(provenance_times(rv_cmp_gt(x,one), rv_cmp_lt(x,two)),
                                method, args) - 0.135905) < 0.015 AS ok
FROM cco, (VALUES ('default', NULL), ('monte-carlo', '20000')) v(method, args)
ORDER BY method;
RESET provsql.hybrid_evaluation;

-- x where x > 1, 0 elsewhere: its mean is the density of x at 1, not
-- P(x > 1) E[x] = 0
SELECT abs(expected(m) - 0.241971) < 0.03 AS mean,
       abs(variance(m) - 0.342076) < 0.06 AS variance,
       abs(moment(m, 2) - 0.400626) < 0.06 AS moment
FROM (SELECT mixture(rv_cmp_gt(x,one), x, zero) AS m FROM cco) q;

-- A rare event keeps the accuracy requested, whatever provsql.rv_mc_samples
SET provsql.rv_mc_samples = 1000;
SELECT method,
       abs(probability_evaluate(provenance_times(rv_cmp_gt(x+y*x, 6::random_variable),
                                                 rv_cmp_gt(y*y, one)),
                                method, 'epsilon=0.05,delta=0.001')
           / 0.00183851 - 1) < 0.05 AS ok
FROM cco, (VALUES ('relative'), ('stopping-rule')) v(method)
ORDER BY method;
RESET provsql.rv_mc_samples;

DROP TABLE cco;
RESET provsql.monte_carlo_seed;
