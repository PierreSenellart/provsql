\set ECHO none
\pset format unaligned
SET client_min_messages = warning;

-- Tracking of data modifications for users who are not superusers
CREATE ROLE provsql_test_carol;
CREATE ROLE provsql_test_dave;
CREATE SCHEMA provsql_test_updates;
GRANT ALL ON SCHEMA provsql_test_updates TO provsql_test_carol, provsql_test_dave;
SET search_path TO provsql_test_updates,provsql;

SET ROLE provsql_test_carol;
CREATE TABLE ouu_t(i int);
CREATE TABLE ouu_log(who text, op text);
GRANT INSERT ON ouu_log TO PUBLIC;
SELECT add_provenance('ouu_t');
GRANT SELECT, INSERT, DELETE ON ouu_t TO provsql_test_dave;

-- A trigger of the owner of the table never gets the rights of the owner of
-- ProvSQL
CREATE FUNCTION ouu_who() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  INSERT INTO provsql_test_updates.ouu_log VALUES (current_user, TG_OP);
  RETURN NEW;
END $$;
CREATE TRIGGER ouu_who BEFORE INSERT OR UPDATE ON ouu_t
  FOR EACH ROW EXECUTE PROCEDURE ouu_who();

SET provsql.update_provenance = on;
INSERT INTO ouu_t VALUES (1), (2), (3);
UPDATE ouu_t SET i = 20 WHERE i = 2;
DELETE FROM ouu_t WHERE i = 3;
RESET ROLE;

-- Another user, who may modify the table, but not its provenance
SET ROLE provsql_test_dave;
INSERT INTO ouu_t VALUES (4), (5);
DELETE FROM ouu_t WHERE i = 5;
RESET ROLE;
SET provsql.update_provenance = off;
SELECT DISTINCT who FROM ouu_log ORDER BY who;

-- Everyone sees their own statements in the log
SET provsql.active = off;
SELECT username, count(*) FROM update_provenance
WHERE username LIKE 'provsql_test_%' GROUP BY username ORDER BY username;
SET ROLE provsql_test_dave;
SELECT username, query_type, query FROM update_provenance
WHERE query_type <> 'TRANSACTION' ORDER BY ts;
\set VERBOSITY terse
INSERT INTO update_provenance(query) VALUES ('forged');
UPDATE update_provenance SET query = 'forged';
DELETE FROM update_provenance;
\set VERBOSITY default
RESET provsql.active;
RESET ROLE;

-- What is valid now, whoever modified the table
SET ROLE provsql_test_carol;
CREATE TABLE ouu_result AS
  SELECT i, sr_temporal(provenance(), 'time_validity_view') @> clock_timestamp()
    AS valid FROM ouu_t;
SELECT remove_provenance('ouu_result');
SELECT i, count(*) FROM ouu_result WHERE valid GROUP BY i ORDER BY i;
DROP TABLE ouu_result;

-- Users can undo what they did
SET provsql.active = off;
SELECT undo(provsql) IS NOT NULL AS undone FROM update_provenance
WHERE query_type = 'DELETE';
RESET provsql.active;
CREATE TABLE ouu_result AS
  SELECT i, sr_temporal(provenance(), 'time_validity_view') @> clock_timestamp()
    AS valid FROM ouu_t;
SELECT remove_provenance('ouu_result');
SELECT i, count(*) FROM ouu_result WHERE valid GROUP BY i ORDER BY i;
SELECT provsql AS mine FROM update_provenance WHERE query_type = 'UPDATE' \gset
SELECT get_prob(replace_update(:'mine'::uuid, 0.5));
RESET ROLE;

-- Not what others did, nor without the right to modify the provenance
SELECT provsql AS other FROM update_provenance
WHERE query_type = 'DELETE' AND username = 'provsql_test_carol' \gset
SET ROLE provsql_test_dave;
SELECT undo(:'other'::uuid) = :'other'::uuid AS not_found;
CREATE FUNCTION ouu_error(command text) RETURNS text LANGUAGE plpgsql AS $$
BEGIN
  EXECUTE command;
  RETURN 'no error';
EXCEPTION WHEN raise_exception THEN
  RETURN regexp_replace(SQLERRM, '[0-9a-f-]{36}', '<token>');
END $$;
SELECT ouu_error(format('SELECT replace_update(%L, 0.5)', :'other'));
SELECT ouu_error(format('SELECT record_statement(''REPLACE'', %L)', :'other'));
SET provsql.active = off;
\set VERBOSITY terse
SELECT undo(provsql) IS NOT NULL AS logged FROM update_provenance
WHERE query_type = 'DELETE';
\set VERBOSITY default
RESET provsql.active;

-- A superuser undoing something of their own goes through all the tables, but
-- triggers on those of other users still do not get superuser rights
RESET ROLE;
SET ROLE provsql_test_carol;
TRUNCATE ouu_log;
RESET ROLE;
CREATE TABLE ouu_admin(i int);
SELECT add_provenance('ouu_admin');
SET provsql.update_provenance = on;
INSERT INTO ouu_admin VALUES (1);
SET provsql.update_provenance = off;
SET provsql.active = off;
SELECT undo(provsql) IS NOT NULL AS undone FROM update_provenance
WHERE query LIKE 'INSERT INTO ouu_admin%';
SELECT DISTINCT who FROM ouu_log;
RESET provsql.active;
SET ROLE provsql_test_dave;

-- Policies that the owner of a table forces on themselves do not hide the
-- rows of others from the tracking
RESET ROLE;
SET ROLE provsql_test_carol;
CREATE TABLE ouu_forced(i int, who text);
SELECT add_provenance('ouu_forced');
INSERT INTO ouu_forced VALUES (1, 'provsql_test_dave');
CREATE POLICY ouu_own ON ouu_forced USING (who = current_user);
ALTER TABLE ouu_forced ENABLE ROW LEVEL SECURITY;
ALTER TABLE ouu_forced FORCE ROW LEVEL SECURITY;
GRANT ALL ON ouu_forced TO provsql_test_dave;
RESET ROLE;
SET ROLE provsql_test_dave;
SET provsql.update_provenance = on;
DELETE FROM ouu_forced;
INSERT INTO ouu_forced VALUES (2, 'provsql_test_dave');
SET provsql.update_provenance = off;
SET provsql.active = off;
SELECT i, get_gate_type(provsql) FROM ouu_forced ORDER BY i;
RESET provsql.active;

-- The trigger that stamps the log can only serve there
CREATE TABLE ouu_mine(provsql uuid);
CREATE TRIGGER ouu_stamp AFTER INSERT ON ouu_mine
  FOR EACH ROW EXECUTE PROCEDURE stamp_commit_time();
\set VERBOSITY terse
INSERT INTO ouu_mine VALUES (:'other');
\set VERBOSITY default
RESET ROLE;

DROP SCHEMA provsql_test_updates CASCADE;
DELETE FROM update_provenance
WHERE username LIKE 'provsql_test_%' OR query LIKE '%ouu_admin%';
DROP ROLE provsql_test_carol;
DROP ROLE provsql_test_dave;
RESET provsql.update_provenance;
RESET client_min_messages;
