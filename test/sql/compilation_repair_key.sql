\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- The rewriting of a repair_key block of 3 alternatives or more creates
-- several inputs without a UUID: each must keep its own probability and its
-- own variable in a d-DNNF, whichever way it is built.

CREATE TABLE crk_witness AS SELECT i AS id FROM generate_series(1,4) i;
SELECT add_provenance('crk_witness');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM crk_witness; END $$;

CREATE TABLE crk_block(k int, id int, p float);
INSERT INTO crk_block VALUES
  (1, 1, 0.2), (1, 2, 0.3), (1, 3, 0.5),               -- sums to 1
  (2, 1, 0.1), (2, 2, 0.15), (2, 3, 0.2), (2, 4, 0.35); -- sums to 0.8
SELECT repair_key('crk_block', 'k');
DO $$ BEGIN PERFORM set_prob(provenance(), p) FROM crk_block; END $$;

-- Alternative i is joined with i witnesses:
-- P(1) = 0.2*0.5 + 0.3*0.75 + 0.5*0.875 = 0.7625
-- P(2) = 0.1*0.5 + 0.15*0.75 + 0.2*0.875 + 0.35*0.9375 = 0.665625
CREATE TABLE crk_q AS SELECT k, provenance() AS tok
  FROM (SELECT DISTINCT b.k FROM crk_witness w JOIN crk_block b ON w.id <= b.id) t;
SELECT remove_provenance('crk_q');

-- The NNF export uses the variables of the CNF, several of which have no UUID.
SET provsql.active = off;
SELECT k,
       (SELECT count(*) FROM tseytin_cnf_mapping(tok) WHERE gate IS NULL) AS no_uuid,
       (SELECT array_agg(DISTINCT abs(l[1]::int) ORDER BY abs(l[1]::int))
          FROM regexp_matches(compile_to_ddnnf(tok, 'tree-decomposition'),
                              'L (-?[0-9]+)', 'g') l)
       = (SELECT array_agg(variable ORDER BY variable)
          FROM tseytin_cnf_mapping(tok)) AS same_variables
FROM crk_q ORDER BY k;
SELECT k, round(probability_evaluate(tok, 'tree-decomposition')::numeric, 6) AS treedec
FROM crk_q ORDER BY k;

\if `which d4 > /dev/null 2>&1 && echo true || echo false`
SELECT k, round(probability_evaluate(tok, 'compilation', 'd4')::numeric, 6) AS d4,
       round(probability_evaluate(provenance_not(tok), 'compilation', 'd4')::numeric, 6) AS d4_not
FROM crk_q ORDER BY k;
\else
\echo 'SKIPPING: d4 not available'
\endif
SET provsql.active = on;

DROP TABLE crk_q;
DROP TABLE crk_block;
DROP TABLE crk_witness;
