\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- WITH ... INSERT INTO t SELECT is INSERT INTO t WITH ... SELECT: the
-- provenance of the rows of the WITH queries goes to the inserted rows.

CREATE TABLE iw_w(id int, g int);
INSERT INTO iw_w VALUES (1, 1), (2, 1), (3, 2);
SELECT add_provenance('iw_w');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM iw_w; END $$;
CREATE TABLE iw_t(id int, src text);
SELECT add_provenance('iw_t');
CREATE TABLE iw_u(id int, p float);
CREATE TABLE iw_k(id int PRIMARY KEY, n int);
SELECT add_provenance('iw_k');

WITH s AS (SELECT id FROM iw_w) INSERT INTO iw_t SELECT id, 'plain' FROM s;
-- 0.75 for the group of two rows
WITH s AS (SELECT DISTINCT g FROM iw_w) INSERT INTO iw_t SELECT g, 'distinct' FROM s;
-- A CTE reading another, one of the source itself, and nested reads
WITH s AS (SELECT id, g FROM iw_w), r AS (SELECT DISTINCT g FROM s)
  INSERT INTO iw_t WITH z AS (SELECT g FROM r)
    SELECT x.g, 'nested' FROM (SELECT z.g FROM z JOIN r ON z.g = r.g) x;
-- Read twice: 0.5, not 0.25, for the same tuple
WITH s AS (SELECT id FROM iw_w)
  INSERT INTO iw_t SELECT a.id, 'twice' FROM s a JOIN s b ON a.id = b.id;
WITH s AS (SELECT id FROM iw_w)
  INSERT INTO iw_t SELECT id, 'union' FROM s WHERE id = 1
    UNION SELECT id, 'union' FROM s WHERE id = 1;
-- No tracked relation: fresh tokens, as before
WITH s AS (SELECT 7 AS id) INSERT INTO iw_t SELECT id, 'untracked' FROM s;

CREATE TABLE iw_res AS
  SELECT src, id, round(probability_evaluate(provenance())::numeric, 4) AS prob FROM iw_t;
SELECT remove_provenance('iw_res');
SELECT * FROM iw_res ORDER BY src, id;

-- provenance() in the WITH clause
WITH s AS (SELECT g, probability_evaluate(provenance()) AS p FROM iw_w GROUP BY g)
  INSERT INTO iw_u SELECT g, p FROM s;
SELECT id, round(p::numeric, 4) AS p FROM iw_u ORDER BY id;

-- The WITH queries stay where they are: the loss is reported
\set VERBOSITY terse
WITH s AS (SELECT DISTINCT g FROM iw_w)
  INSERT INTO iw_k SELECT g, 0 FROM s
  ON CONFLICT (id) DO UPDATE SET n = (SELECT count(*) FROM s);
WITH s AS (SELECT DISTINCT g FROM iw_w)
  INSERT INTO iw_t WITH s AS (SELECT g + 100 AS g FROM s) SELECT g, 'shadow' FROM s;
WITH s AS (SELECT id, probability_evaluate(provenance()) AS q FROM iw_w)
  INSERT INTO iw_u SELECT id, q FROM s RETURNING (SELECT count(*) FROM s);

DROP TABLE iw_w, iw_t, iw_u, iw_k, iw_res;
