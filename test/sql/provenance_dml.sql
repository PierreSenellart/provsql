\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- provenance() in a data-modifying statement: the provenance of the row in
-- the SET and WHERE clauses of UPDATE and DELETE, refused elsewhere, where it
-- would otherwise be the semiring one whatever the row.

CREATE TABLE pd_a(id int, p float);
INSERT INTO pd_a VALUES (1), (2), (3);
SELECT add_provenance('pd_a');
CREATE TABLE pd_b(id int);
INSERT INTO pd_b VALUES (1), (2);
SELECT add_provenance('pd_b');
CREATE TABLE pd_u(id int PRIMARY KEY, p float, tok uuid);
INSERT INTO pd_u VALUES (1), (2), (3);
DO $$ BEGIN
  PERFORM set_prob(provenance(), id*0.2) FROM pd_a;
  PERFORM set_prob(provenance(), 0.5) FROM pd_b;
END $$;

-- The row's own token: 0.2, 0.4, 0.6
UPDATE pd_a SET p = probability_evaluate(provenance());
SET provsql.active = off;
SELECT id, round(p::numeric, 4) AS p FROM pd_a ORDER BY id;
SET provsql.active = on;

-- Joined with a tracked table: times 0.5 for ids 1 and 2
UPDATE pd_a SET p = probability_evaluate(provenance())
  FROM pd_b WHERE pd_a.id = pd_b.id;
SET provsql.active = off;
SELECT id, round(p::numeric, 4) AS p FROM pd_a ORDER BY id;
SET provsql.active = on;

-- An untracked target: the provenance of the tracked row it is joined with
UPDATE pd_u SET p = probability_evaluate(provenance())
  FROM pd_a LEFT JOIN (VALUES (1)) v(i) ON v.i = pd_a.id WHERE pd_u.id = pd_a.id;
SELECT id, round(p::numeric, 4) AS p FROM pd_u ORDER BY id;

-- No tracked relation: the semiring one
UPDATE pd_u SET tok = provenance();
SELECT count(*) FROM pd_u WHERE tok = gate_one();

-- WHERE, replace_input, and storing the token itself
UPDATE pd_a SET provsql = replace_input(provenance(), 0.9) WHERE id = 1;
UPDATE pd_a SET provsql = provenance() WHERE id = 2;
DELETE FROM pd_a WHERE probability_evaluate(provenance()) > 0.5 AND id > 1;
DELETE FROM pd_u USING pd_a
  WHERE pd_u.id = pd_a.id AND probability_evaluate(provenance()) < 0.5;
SELECT id FROM pd_u ORDER BY id;
CREATE TABLE pd_res AS
  SELECT id, round(probability_evaluate(provenance())::numeric, 4) AS prob FROM pd_a;
SELECT remove_provenance('pd_res');
SELECT * FROM pd_res ORDER BY id;

-- In a WITH clause
WITH d AS (UPDATE pd_a SET p = probability_evaluate(provenance())
           WHERE id = 1 RETURNING id, p)
  SELECT id, round(p::numeric, 4) AS p FROM d;

-- Refused, instead of the semiring one
\set VERBOSITY terse
UPDATE pd_a SET p = 0 RETURNING provenance();
DELETE FROM pd_a RETURNING provenance();
INSERT INTO pd_a(id) VALUES (4) RETURNING provenance();
INSERT INTO pd_u(id) VALUES (3) ON CONFLICT (id) DO UPDATE SET tok = provenance();
UPDATE pd_u SET p = s.q
  FROM (SELECT id, probability_evaluate(provenance()) AS q FROM pd_a) s
  WHERE pd_u.id = s.id;
UPDATE pd_u SET p = probability_evaluate(provenance())
  FROM (SELECT DISTINCT id FROM pd_a) s WHERE pd_u.id = s.id;
UPDATE pd_u SET p = (SELECT probability_evaluate(provenance())
                     FROM pd_a WHERE pd_a.id = pd_u.id);
UPDATE pd_u SET p = probability_evaluate(provenance())
  FROM pd_a LEFT JOIN pd_b ON pd_a.id = pd_b.id WHERE pd_u.id = pd_a.id;
WITH s AS (SELECT DISTINCT id FROM pd_a)
  UPDATE pd_u SET p = probability_evaluate(provenance()) FROM s WHERE pd_u.id = s.id;
WITH s AS (SELECT id, probability_evaluate(provenance()) AS q FROM pd_a)
  INSERT INTO pd_u SELECT 10 + id, q FROM s;

-- The token is read with the rights of the user
CREATE ROLE pd_user;
GRANT USAGE ON SCHEMA provsql_test TO pd_user;
GRANT UPDATE ON pd_a TO pd_user;
SET ROLE pd_user;
UPDATE pd_a SET p = probability_evaluate(provenance());
RESET ROLE;
GRANT SELECT ON pd_a TO pd_user;
SET ROLE pd_user;
UPDATE pd_a SET p = probability_evaluate(provenance());
RESET ROLE;
-- Policies of SELECT do not apply to an UPDATE that reads no column
ALTER TABLE pd_a ENABLE ROW LEVEL SECURITY;
CREATE POLICY pd_upd ON pd_a FOR UPDATE USING (true);
CREATE POLICY pd_sel ON pd_a FOR SELECT USING (id = 1);
SET ROLE pd_user;
UPDATE pd_a SET p = probability_evaluate(provenance());
UPDATE pd_a SET p = 7 * probability_evaluate(provenance()) WHERE id > 0;
RESET ROLE;
SET provsql.active = off;
SELECT id, round(p::numeric, 4) AS p FROM pd_a ORDER BY id;
SET provsql.active = on;

DROP TABLE pd_a, pd_b, pd_u, pd_res;
REVOKE USAGE ON SCHEMA provsql_test FROM pd_user;
DROP ROLE pd_user;
