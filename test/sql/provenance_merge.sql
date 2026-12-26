\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- provenance() is refused in MERGE, where it would be the semiring one
CREATE TABLE pm_a(id int);
INSERT INTO pm_a VALUES (1);
SELECT add_provenance('pm_a');
CREATE TABLE pm_u(id int, tok uuid);
INSERT INTO pm_u VALUES (1);
\set VERBOSITY terse
MERGE INTO pm_u USING pm_a ON pm_u.id = pm_a.id
  WHEN MATCHED THEN UPDATE SET tok = provenance();
MERGE INTO pm_u USING pm_a ON pm_u.id = pm_a.id
  WHEN MATCHED THEN UPDATE SET id = 2;
SELECT id, tok FROM pm_u;
DROP TABLE pm_a, pm_u;
