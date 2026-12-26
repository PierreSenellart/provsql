\set ECHO none
\pset format unaligned
SET search_path TO provsql_test, provsql;

SET client_min_messages = WARNING;
DROP DATABASE IF EXISTS provsql_test_aux;
RESET client_min_messages;

-- Test 1: Circuit isolation across databases
SELECT get_nb_gates() AS gates_before \gset

CREATE DATABASE provsql_test_aux;
\c provsql_test_aux

CREATE EXTENSION IF NOT EXISTS "uuid-ossp";
CREATE EXTENSION provsql;
CREATE SCHEMA provsql_test;
SET search_path TO provsql_test, provsql;

CREATE TABLE t (x int);
SELECT add_provenance('t');
INSERT INTO t VALUES (1), (2), (3);
DO $$ BEGIN PERFORM 1 FROM t; END $$;

SELECT get_nb_gates() > 0 AS aux_has_gates;

-- Test 2: mmap files are created per-database and removed with the database
\c contrib_regression
SET search_path TO provsql_test, provsql;

SELECT get_nb_gates() = :gates_before AS primary_unaffected;

SELECT oid::text AS aux_oid
FROM pg_database
WHERE datname = 'provsql_test_aux' \gset

SELECT count(*) AS mmap_files
FROM pg_ls_dir('base/' || :'aux_oid')
WHERE pg_ls_dir LIKE 'provsql_%.mmap';

DROP DATABASE provsql_test_aux;

SELECT count(*) AS aux_dir_gone
FROM pg_ls_dir('base')
WHERE pg_ls_dir = :'aux_oid';

-- Test 3: the worker does not keep the files of the dropped database open
-- (what it maps can be read on Linux only; elsewhere, nothing is checked).
-- It has no database connection, hence is not in pg_stat_activity: it is
-- looked for among the children of the postmaster.
SELECT count(*) AS files_still_open
FROM (SELECT split_part(pg_read_file('postmaster.pid'), E'\n', 1) AS pid) postmaster,
     regexp_split_to_table(
       trim(pg_read_file('/proc/' || pid || '/task/' || pid || '/children',
                         0, 1000000, true)), ' ') AS child,
     regexp_matches(
       CASE WHEN encode(pg_read_binary_file('/proc/' || child || '/cmdline',
                                            0, 1000, true), 'escape')
                 LIKE '%ProvSQL MMap%'
            THEN pg_read_file('/proc/' || child || '/maps', 0, 10000000, true)
       END,
       '/base/' || :'aux_oid' || '/', 'g');

-- Test 4: after a change of tablespace, the worker uses the moved files, not
-- the deleted originals, where what is written would be lost
SET client_min_messages = WARNING;
DROP DATABASE IF EXISTS provsql_test_moved;
DROP TABLESPACE IF EXISTS provsql_test_ts;
RESET client_min_messages;
SET allow_in_place_tablespaces = on;
CREATE TABLESPACE provsql_test_ts LOCATION '';
CREATE DATABASE provsql_test_moved;
SELECT oid::text AS moved_oid
FROM pg_database
WHERE datname = 'provsql_test_moved' \gset

\c provsql_test_moved
SET client_min_messages = WARNING;
CREATE EXTENSION IF NOT EXISTS "uuid-ossp";
CREATE EXTENSION provsql;
SET search_path TO public, provsql;
CREATE TABLE t (x int);
SELECT add_provenance('t');
INSERT INTO t VALUES (1);
DO $$ BEGIN PERFORM set_prob(provenance(), 0.25) FROM t; END $$;

\c contrib_regression
ALTER DATABASE provsql_test_moved SET TABLESPACE provsql_test_ts;

\c provsql_test_moved
SET search_path TO public, provsql;
INSERT INTO t VALUES (2);
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM t WHERE x = 2; END $$;
CREATE TABLE r AS SELECT x, probability_evaluate(provenance()) AS p FROM t;
SELECT remove_provenance('r');
SELECT x, p FROM r ORDER BY x;

\c contrib_regression
SELECT count(*) AS old_files_still_open
FROM (SELECT split_part(pg_read_file('postmaster.pid'), E'\n', 1) AS pid) postmaster,
     regexp_split_to_table(
       trim(pg_read_file('/proc/' || pid || '/task/' || pid || '/children',
                         0, 1000000, true)), ' ') AS child,
     regexp_matches(
       CASE WHEN encode(pg_read_binary_file('/proc/' || child || '/cmdline',
                                            0, 1000, true), 'escape')
                 LIKE '%ProvSQL MMap%'
            THEN pg_read_file('/proc/' || child || '/maps', 0, 10000000, true)
       END,
       '/base/' || :'moved_oid' || '/', 'g');

DROP DATABASE provsql_test_moved;
DROP TABLESPACE provsql_test_ts;
