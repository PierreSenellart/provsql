\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;
SET client_min_messages = warning;

-- ProvSQL for users who are not superusers.
CREATE ROLE provsql_test_alice;
CREATE ROLE provsql_test_bob;
CREATE SCHEMA provsql_test_user;
GRANT ALL ON SCHEMA provsql_test_user TO provsql_test_alice, provsql_test_bob;
SET search_path TO provsql_test_user,provsql;

SET ROLE provsql_test_alice;

-- Dropping a table that ProvSQL does not track
CREATE TABLE ou_plain(i int);
DROP TABLE ou_plain;

CREATE TABLE ou_t AS SELECT i, i%3 AS k FROM generate_series(1,6) i;
SELECT add_provenance('ou_t');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM ou_t; END $$;

-- Tables derived from a tracked one
CREATE TABLE ou_derived AS SELECT i FROM ou_t;
SELECT (get_table_info('ou_derived'::regclass)).kind;
CREATE TABLE ou_block AS SELECT i, i%2 AS k FROM generate_series(1,4) i;
SELECT repair_key('ou_block', 'k');
SELECT (get_table_info('ou_block'::regclass)).kind;

-- Evaluation
CREATE TABLE ou_result AS
  SELECT k, probability_evaluate(provenance()) AS p FROM ou_t GROUP BY k;
SELECT remove_provenance('ou_result');
SELECT * FROM ou_result ORDER BY k;
SELECT count(*) > 0 AS has_tools FROM tools;

-- Mappings, whose rows follow those of the table.  A trigger on a mapping runs
-- with the rights of its owner, not with those of the owner of ProvSQL.
SELECT create_provenance_mapping('ou_snapshot', 'ou_t', 'i');
SELECT create_provenance_mapping('ou_maintained', 'ou_t', 'i', maintained => true);
CREATE TABLE ou_log(who text, op text);
CREATE FUNCTION ou_who() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  INSERT INTO provsql_test_user.ou_log VALUES (current_user, TG_TABLE_NAME);
  RETURN NEW;
END $$;
CREATE TRIGGER ou_who BEFORE INSERT ON ou_snapshot
  FOR EACH ROW EXECUTE PROCEDURE ou_who();
CREATE TRIGGER ou_who BEFORE INSERT ON ou_maintained
  FOR EACH ROW EXECUTE PROCEDURE ou_who();
INSERT INTO ou_t(i, k) VALUES (7, 1), (NULL, 2);
UPDATE ou_t SET provsql = provsql.replace_input(provsql, 0.3) WHERE i = 1;
SELECT value, count(*) FROM ou_maintained GROUP BY value ORDER BY value;
SELECT value, count(*) FROM ou_snapshot GROUP BY value ORDER BY value;
SELECT who, op, count(*) FROM ou_log GROUP BY who, op ORDER BY op;
GRANT SELECT, INSERT ON ou_t TO provsql_test_bob;

-- So does what the type of a column defines
CREATE TYPE ou_token AS (who text);
CREATE FUNCTION ou_to_token(uuid) RETURNS ou_token LANGUAGE sql AS
  $$ SELECT ROW(current_user::text)::provsql_test_user.ou_token $$;
CREATE CAST (uuid AS ou_token) WITH FUNCTION ou_to_token(uuid) AS ASSIGNMENT;
CREATE TABLE ou_odd(i int, provsql ou_token);
CREATE TRIGGER ou_guard BEFORE INSERT ON ou_odd
  FOR EACH ROW EXECUTE PROCEDURE provsql.provenance_guard();
SET provsql.active = off;
INSERT INTO ou_odd(i) VALUES (1);
SELECT (provsql).who FROM ou_odd;
RESET provsql.active;
RESET ROLE;

-- Not even a conversion that a superuser runs without knowing
SET ROLE provsql_test_alice;
CREATE TYPE ou_enum AS ENUM ('a');
CREATE FUNCTION ou_to_json(ou_enum) RETURNS json LANGUAGE sql AS
  $$ SELECT to_json(current_user::text) $$;
CREATE CAST (ou_enum AS json) WITH FUNCTION ou_to_json(ou_enum);
CREATE TABLE ou_enums(i int, e ou_enum);
INSERT INTO ou_enums VALUES (1, 'a');
SELECT add_provenance('ou_enums');
RESET ROLE;
CREATE TABLE ou_tokens AS SELECT provenance() AS token FROM ou_enums;
SELECT remove_provenance('ou_tokens');
SELECT row_data FROM ou_tokens, resolve_input(token);

-- Nor one to the type of a mapping that a superuser has on the table
SET ROLE provsql_test_alice;
CREATE TABLE ou_retyped(i int, v int);
SELECT add_provenance('ou_retyped');
SELECT create_provenance_mapping('ou_retyped_own', 'ou_retyped', 'v', maintained => true);
RESET ROLE;
SELECT create_provenance_mapping('ou_retyped_admin', 'ou_retyped', 'v', maintained => true);
SET ROLE provsql_test_alice;
INSERT INTO ou_retyped VALUES (1, 1);
CREATE TYPE ou_value AS (x int);
CREATE FUNCTION ou_to_int(ou_value) RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  INSERT INTO provsql_test_user.ou_log VALUES (current_user, 'cast');
  RETURN ($1).x;
END $$;
CREATE CAST (ou_value AS int) WITH FUNCTION ou_to_int(ou_value) AS ASSIGNMENT;
ALTER TABLE ou_retyped DROP COLUMN v;
ALTER TABLE ou_retyped ADD COLUMN v ou_value;
\set VERBOSITY terse
INSERT INTO ou_retyped(i, v) VALUES (2, ROW(2)::ou_value);
\set VERBOSITY default
RESET ROLE;
SELECT count(*) AS admin_values FROM ou_retyped_admin;
-- whereas the owner of both tables gets the conversion, with their own rights
DROP TABLE ou_retyped_admin;
SET ROLE provsql_test_alice;
INSERT INTO ou_retyped(i, v) VALUES (3, ROW(3)::ou_value);
SELECT value FROM ou_retyped_own ORDER BY value;
SELECT who FROM ou_log WHERE op = 'cast';
RESET ROLE;

-- No function that runs as the owner of ProvSQL uses a schema where users may
-- create objects
SELECT proname FROM pg_proc
WHERE pronamespace = 'provsql'::regnamespace AND prosecdef
  AND (proconfig IS NULL OR proconfig::text ~ 'public');

-- Another user
SET ROLE provsql_test_bob;
\set VERBOSITY terse
SELECT add_provenance('ou_block');
SELECT add_provenance('ou_log');
SELECT set_table_info('ou_t'::regclass, 'bid');
SELECT remove_table_info('ou_t'::regclass);
SELECT set_ancestors('ou_t'::regclass);
SELECT remove_ancestors('ou_t'::regclass);
SELECT extend_mapping('ou_maintained'::regclass, 'ou_t'::regclass, 1, gate_one());
-- who cannot read all the tracked tables
SELECT * FROM identify_token(gate_one());
SELECT * FROM resolve_input(gate_one());
-- who can read and extend the table, but not have its mappings maintained
SELECT create_provenance_mapping('ou_copy', 'ou_t', 'i');
SELECT count(*) FROM ou_copy;
SELECT create_provenance_mapping('ou_copy2', 'ou_t', 'i', maintained => true);
INSERT INTO ou_t(i, k) VALUES (8, 1);
\set VERBOSITY default
RESET ROLE;
SELECT (get_table_info('ou_t'::regclass)).kind;
SELECT count(*) AS in_mapping FROM ou_maintained WHERE value = 8;

DROP SCHEMA provsql_test_user CASCADE;
DROP ROLE provsql_test_alice;
DROP ROLE provsql_test_bob;
RESET client_min_messages;
