\set ECHO none
\pset format unaligned

-- Regression: a long-running / hanging external compiler must be
-- interruptible by statement_timeout (and pg_cancel_backend).  ProvSQL
-- runs external tools in their own process group and SIGKILLs that group
-- on a pending cancel, so a tool that ignores SIGINT or forks a worker
-- into another process group (as KCBox/Panini does) is still stopped;
-- before that fix such a tool ran to completion and the timeout was
-- silently ignored.
--
-- We plant a fake "d4" that just sleeps and point
-- provsql.tool_search_path at it, so the compile reliably hangs and the
-- 2s statement_timeout always fires -- a deterministic cancel,
-- independent of machine speed and of whether a real d4 is installed.
--
-- Portability: the fake tool lives under /tmp and is chmod 755 so the
-- backend (possibly a separate `postgres` user) can exec it.  On a
-- runner where /tmp is mounted noexec (some WSL setups), exec fails
-- before the tool runs, so the cancellation path cannot be exercised;
-- we probe for that and skip (matching the expected_1 output).

\! rm -rf /tmp/provsql_extcancel && mkdir -p /tmp/provsql_extcancel && printf '#!/bin/sh\ncase "$1" in --provsql-probe) exit 0 ;; *) exec sleep 30 ;; esac\n' > /tmp/provsql_extcancel/d4 && chmod 755 /tmp/provsql_extcancel /tmp/provsql_extcancel/d4

-- Can the backend actually execute the fake tool here?  (Runs it as the
-- same OS user the backend uses; fails on a noexec /tmp.)
\set CANEXEC `/tmp/provsql_extcancel/d4 --provsql-probe >/dev/null 2>&1 && echo true || echo false`

\if :CANEXEC
CREATE TABLE extc (x int);
INSERT INTO extc VALUES (1), (2), (3), (4);
SELECT add_provenance('extc');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM extc; END $$;

SET provsql.tool_search_path = '/tmp/provsql_extcancel';
SET statement_timeout = '2s';

-- The self-join shares each extc(x) leaf across the OR over the other
-- rows, so the per-group circuit is not read-once and 'compilation'
-- genuinely invokes the (fake, hanging) d4.
DO $$
DECLARE st text;
BEGIN
  BEGIN
    PERFORM probability_evaluate(provenance(), 'compilation', 'd4')
      FROM (SELECT a.x FROM extc a, extc b WHERE a.x <> b.x GROUP BY a.x) q;
  EXCEPTION
    WHEN query_canceled THEN
      RAISE NOTICE 'hanging external tool interrupted by statement_timeout';
      RETURN;
    WHEN OTHERS THEN
      GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE;
      RAISE EXCEPTION 'expected query_canceled, got SQLSTATE %', st;
  END;
  RAISE EXCEPTION 'expected the hanging external tool to be cancelled, but the query completed';
END $$;

RESET statement_timeout;
RESET provsql.tool_search_path;

-- provsql.max_memory counts an external tool: a fake "d4" that builds a
-- 128 MB string, then waits, is stopped once its process group takes the
-- statement past 50 MB, with an error naming the setting (the 10s
-- statement_timeout only guards the test).
\! mkdir -p /tmp/provsql_extcancel/mem && printf '#!/bin/sh\nexec awk '"'"'BEGIN{s="a"; for(i=0;i<27;i++) s=s s; system("sleep 30")}'"'"'\n' > /tmp/provsql_extcancel/mem/d4 && chmod 755 /tmp/provsql_extcancel/mem /tmp/provsql_extcancel/mem/d4
SET provsql.tool_search_path = '/tmp/provsql_extcancel/mem';
SET provsql.max_memory = '50MB';
SET statement_timeout = '10s';
DO $$
BEGIN
  PERFORM probability_evaluate(provenance(), 'compilation', 'd4')
    FROM (SELECT a.x FROM extc a, extc b WHERE a.x <> b.x GROUP BY a.x) q;
  RAISE EXCEPTION 'expected the external tool to be stopped, but the query completed';
EXCEPTION
  WHEN query_canceled THEN
    RAISE EXCEPTION 'expected the memory limit, got the statement_timeout';
  WHEN program_limit_exceeded THEN
    IF SQLERRM LIKE '%external tool%provsql.max_memory%' THEN
      RAISE NOTICE 'external tool stopped by provsql.max_memory';
    ELSE
      RAISE;
    END IF;
END $$;
RESET statement_timeout;

-- A tool is looked up in provsql.tool_search_path at each call: one installed
-- or removed during the session is noticed.  A directory, or a file that is not
-- executable, is not a tool.
SELECT tool_available('provsql-fake-tool') AS absent;
\! printf '#!/bin/sh\n' > /tmp/provsql_extcancel/mem/provsql-fake-tool
SELECT tool_available('provsql-fake-tool') AS not_executable;
\! chmod 755 /tmp/provsql_extcancel/mem/provsql-fake-tool
SELECT tool_available('provsql-fake-tool') AS installed;
\! rm /tmp/provsql_extcancel/mem/provsql-fake-tool && mkdir /tmp/provsql_extcancel/mem/provsql-fake-tool
SELECT tool_available('provsql-fake-tool') AS directory;
\! rmdir /tmp/provsql_extcancel/mem/provsql-fake-tool

-- With the method left to the chooser, only the tool stops: 'd-tree' answers.
CREATE TABLE extc2 AS SELECT i AS id FROM generate_series(1,18) i;
SELECT add_provenance('extc2');
CREATE TABLE extc3 AS SELECT i AS id FROM generate_series(1,18) i;
SELECT add_provenance('extc3');
DO $$ BEGIN
  PERFORM set_prob(provenance(), 0.3) FROM extc2;
  PERFORM set_prob(provenance(), 0.3) FROM extc3;
END $$;
CREATE TABLE extc4 AS
  SELECT 1 AS one FROM extc2 WHERE id = 1
EXCEPT
  SELECT 1 FROM extc2 a JOIN extc3 b ON (b.id*7 + a.id*3) % 5 < 2;
SET provsql.last_eval_method = '';
DO $$
DECLARE r double precision;
BEGIN
  SELECT probability_evaluate(provenance()) INTO r FROM extc4;
  RAISE NOTICE 'p = %, method = %', round(r::numeric, 6),
    current_setting('provsql.last_eval_method');
END $$;
DROP TABLE extc4, extc3, extc2;

RESET provsql.max_memory;
RESET provsql.tool_search_path;
SELECT remove_provenance('extc');
DROP TABLE extc;
\else
\echo 'SKIPPING external_tool_timeout: fake compiler not executable here (noexec /tmp?)'
\endif

\! rm -rf /tmp/provsql_extcancel
