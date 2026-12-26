-- ----------------------------------------------------------------------
-- provsql 1.14.1 -> 1.15.0
--
--   * The triggers on tracked tables run with the rights of the owner of the
--     table instead of those of the owner of the extension.  This applies to
--     the tables that are already tracked.
--   * Functions that do not need the rights of the owner of the extension
--     run as their caller.
--   * ProvSQL can be used, data modification tracking included, without
--     being a superuser.  Users see their own statements only in
--     update_provenance.
--   * Functions that read or evaluate a circuit tell the planner that they
--     are costly.
--   * ANALYZE works on a table with a random_variable column, and no longer
--     warns about agg_token columns.
-- ----------------------------------------------------------------------

SET LOCAL search_path TO provsql;

-- ----------------------------------------------------------------------
-- 1. Functions that now run as their caller
-- ----------------------------------------------------------------------

-- (delete_statement_trigger is defined again below on PostgreSQL 14+.)
ALTER FUNCTION cond(uuid, uuid) SECURITY INVOKER;
ALTER FUNCTION given(uuid) SECURITY INVOKER;
ALTER FUNCTION given(boolean) SECURITY INVOKER;
ALTER FUNCTION delete_statement_trigger() SECURITY INVOKER;
ALTER FUNCTION set_table_info(oid, text, smallint[]) SECURITY INVOKER;
ALTER FUNCTION remove_table_info(oid) SECURITY INVOKER;
ALTER FUNCTION set_ancestors(oid, oid[]) SECURITY INVOKER;
ALTER FUNCTION remove_ancestors(oid) SECURITY INVOKER;
ALTER FUNCTION add_provenance(regclass) SECURITY INVOKER;
ALTER FUNCTION provenance_case(uuid[]) SECURITY INVOKER;
ALTER FUNCTION agg_token_uuid(agg_token) SECURITY INVOKER;
ALTER FUNCTION agg_value_gate(numeric) SECURITY INVOKER;
ALTER FUNCTION agg_arith_make(integer, uuid[], numeric) SECURITY INVOKER;
ALTER FUNCTION agg_token_cond(agg_token, uuid) SECURITY INVOKER;
ALTER FUNCTION random_variable_cond(random_variable, uuid) SECURITY INVOKER;
ALTER FUNCTION evidence_as_observation(uuid) SECURITY INVOKER;
ALTER FUNCTION observe(random_variable, double precision) SECURITY INVOKER;
ALTER FUNCTION shapley_observe(uuid, uuid, text) SECURITY INVOKER;
ALTER FUNCTION rv_stat_sum_tokens(uuid[], integer) SECURITY INVOKER;
ALTER FUNCTION covar_pop_rv_ffunc(uuid[]) SECURITY INVOKER;
ALTER FUNCTION covar_samp_rv_ffunc(uuid[]) SECURITY INVOKER;
ALTER FUNCTION corr_rv_ffunc(uuid[]) SECURITY INVOKER;
ALTER FUNCTION stddev_pop_rv_ffunc(uuid[]) SECURITY INVOKER;
ALTER FUNCTION stddev_samp_rv_ffunc(uuid[]) SECURITY INVOKER;
ALTER FUNCTION rv_percentile_make(double precision, uuid[]) SECURITY INVOKER;
ALTER FUNCTION expected(anyelement, uuid, text, text) SECURITY INVOKER;
ALTER FUNCTION agg_defined_event(uuid) SECURITY INVOKER;
ALTER FUNCTION agg_raw_moment(agg_token, integer, uuid, text, text) SECURITY INVOKER;
ALTER FUNCTION variance(anyelement, uuid, text, text) SECURITY INVOKER;
ALTER FUNCTION moment(anyelement, integer, uuid, text, text) SECURITY INVOKER;
ALTER FUNCTION quantile(anyelement, double precision, uuid, text, text) SECURITY INVOKER;
ALTER FUNCTION support(anyelement, uuid, text, text) SECURITY INVOKER;
ALTER FUNCTION central_moment(anyelement, integer, uuid, text, text) SECURITY INVOKER;
ALTER FUNCTION covariance(random_variable, random_variable, uuid) SECURITY INVOKER;
ALTER FUNCTION stddev(random_variable, uuid) SECURITY INVOKER;
ALTER FUNCTION correlation(random_variable, random_variable, uuid) SECURITY INVOKER;
ALTER FUNCTION entropy(random_variable, uuid) SECURITY INVOKER;
ALTER FUNCTION kl(random_variable, random_variable) SECURITY INVOKER;
ALTER FUNCTION mutual_information(random_variable, random_variable) SECURITY INVOKER;

-- ----------------------------------------------------------------------
-- 2. Functions that keep these rights: they write the metadata only
-- ----------------------------------------------------------------------

ALTER FUNCTION migrate_table_info() SET search_path=pg_catalog,pg_temp;
ALTER FUNCTION cleanup_table_info() SECURITY DEFINER;
ALTER FUNCTION cleanup_table_info() SET search_path=pg_catalog,pg_temp;

-- ----------------------------------------------------------------------
-- 3. Provenance mappings, and the trigger that maintains them
-- ----------------------------------------------------------------------

CREATE OR REPLACE FUNCTION register_provenance_mapping(
  mapping oid, source oid, attribute name, maintained boolean)
  RETURNS void AS
  'provsql','register_provenance_mapping' LANGUAGE C STRICT;

CREATE OR REPLACE FUNCTION extend_mapping(
  mapping oid, source oid, value anyelement, token uuid)
  RETURNS void AS
  'provsql','extend_mapping' LANGUAGE C;

CREATE OR REPLACE FUNCTION carry_mapping(
  mapping oid, source oid, old_token uuid, new_token uuid)
  RETURNS void AS
  'provsql','carry_mapping' LANGUAGE C STRICT;

CREATE OR REPLACE FUNCTION provenance_guard()
  RETURNS TRIGGER AS
  'provsql','provenance_guard' LANGUAGE C;

CREATE OR REPLACE FUNCTION provenance_guard_body()
  RETURNS TRIGGER AS $$
DECLARE
  _m RECORD;
BEGIN
  IF TG_OP = 'INSERT' THEN
    IF NEW.provsql IS NULL THEN
      -- A genuine insert: mint a fresh atomic input variable. This is the
      -- one place a new input token is born, so it is also where any
      -- maintained mapping on this table is extended (keyed to that token).
      -- Data-modification re-insertions (INSERT ... SELECT * FROM OLD_TABLE)
      -- carry a supplied provsql and take the ELSE branch, so they are
      -- correctly skipped: the validity stays keyed to the original input,
      -- which is exactly the child a later monus/update gate wraps.
      NEW.provsql := pg_catalog.gen_random_uuid();
      FOR _m IN SELECT mapping, attribute
                  FROM provsql.provenance_mapping_registry
                 WHERE source = TG_RELID AND maintained
      LOOP
        EXECUTE format('SELECT provsql.extend_mapping(%s, %s, ($1).%I, $2)',
                       _m.mapping, TG_RELID, _m.attribute)
          USING NEW, NEW.provsql;
      END LOOP;
    ELSE
      PERFORM provsql.set_table_info(TG_RELID, 'opaque');
    END IF;
  ELSIF TG_OP = 'UPDATE' THEN
    IF NEW.provsql IS DISTINCT FROM OLD.provsql THEN
      IF provsql.is_fresh_leaf(NEW.provsql) THEN
        -- A replacement leaf minted by provsql.replace_input /
        -- replace_block in this transaction: an independent fresh leaf by
        -- construction, so the table's kind survives.  Carry the
        -- maintained mappings over from the token it replaces, the same
        -- job the INSERT branch does for a new row.
        FOR _m IN SELECT mapping, attribute
                    FROM provsql.provenance_mapping_registry WHERE source = TG_RELID
        LOOP
          PERFORM provsql.carry_mapping(_m.mapping, TG_RELID,
                                        OLD.provsql, NEW.provsql);
        END LOOP;
      ELSE
        PERFORM provsql.set_table_info(TG_RELID, 'opaque');
      END IF;
    END IF;
  END IF;
  RETURN NEW;
END;
$$ LANGUAGE plpgsql SET search_path=provsql,pg_temp,public;

-- gen_random_uuid() is built in from PostgreSQL 13 on; before that, uuid-ossp
-- provides the generator, as in the installation script.
DO $do$
BEGIN
  IF current_setting('server_version_num')::int < 130000 THEN
    EXECUTE replace(
      pg_get_functiondef('provsql.provenance_guard_body()'::regprocedure),
      'pg_catalog.gen_random_uuid()', 'public.uuid_generate_v4()');
  END IF;
END $do$;

CREATE OR REPLACE FUNCTION create_provenance_mapping(
  newtbl text,
  oldtbl regclass,
  att text,
  preserve_case bool DEFAULT 'f',
  maintained bool DEFAULT false
) RETURNS void AS
$$
DECLARE
BEGIN
  -- Idempotence: when the mapping table already exists, leave it alone
  -- with a NOTICE (re-runnable setup scripts / notebook cells). Drop it
  -- first to rebuild a stale mapping.
  IF (CASE WHEN preserve_case THEN to_regclass(format('%I', newtbl))
           ELSE to_regclass(newtbl) END) IS NOT NULL THEN
    RAISE NOTICE 'mapping table % already exists', newtbl;
    RETURN;
  END IF;
  -- ON COMMIT DROP only fires at COMMIT: several mapping creations in
  -- one transaction (a notebook cell, a setup script run via psql -1)
  -- would otherwise collide on the leftover temp table. The to_regclass
  -- probe (rather than DROP IF EXISTS) keeps the first call NOTICE-free.
  IF to_regclass('pg_temp.tmp_provsql') IS NOT NULL THEN
    DROP TABLE tmp_provsql;
  END IF;
  EXECUTE format('CREATE TEMP TABLE tmp_provsql ON COMMIT DROP AS TABLE %s', oldtbl);
  ALTER TABLE tmp_provsql RENAME provsql TO provenance;
  -- The mapping is keyed by gate identity (input-token UUIDs), so peel any
  -- transparent annotation wrapper (e.g. the inversion-free certificate a
  -- certified query attaches to its row roots) off the captured tokens.
  UPDATE tmp_provsql SET provenance = provsql.strip_annotations(provenance)
    WHERE provsql.get_gate_type(provenance) = 'annotation';
  IF preserve_case THEN
    EXECUTE format('CREATE TABLE %I AS SELECT %s AS value, provenance FROM tmp_provsql', newtbl, att);
    EXECUTE format('CREATE INDEX ON %I(provenance)', newtbl);
  ELSE
    EXECUTE format('CREATE TABLE %s AS SELECT %s AS value, provenance FROM tmp_provsql', newtbl, att);
    EXECUTE format('CREATE INDEX ON %s(provenance)', newtbl);
  END IF;
  -- Register the mapping.  When maintained, genuine inserts into oldtbl
  -- keep it current (see provenance_guard); keyed to the input token, so
  -- it survives the provsql rewrites that data modification performs.
  -- A snapshot mapping is registered too, so that replacing a row's input
  -- gate (provsql.replace_input) carries the row's value over to the new
  -- token: the tuple is the same one, only its token moved.
  IF maintained OR (SELECT pg_has_role(relowner, 'USAGE')
                      FROM pg_class WHERE oid = oldtbl) THEN
    PERFORM provsql.register_provenance_mapping(
      (CASE WHEN preserve_case THEN to_regclass(format('%I', newtbl))
            ELSE to_regclass(newtbl) END)::oid,
      oldtbl::oid, att::name, maintained);
  END IF;
END
$$ LANGUAGE plpgsql;

GRANT SELECT ON tool_overrides, tools TO PUBLIC;
GRANT SELECT ON provenance_mapping_registry TO PUBLIC;

-- ----------------------------------------------------------------------
-- 4. Functions that read all the tracked tables
-- ----------------------------------------------------------------------

CREATE OR REPLACE FUNCTION table_rows_to_jsonb(rel oid, token uuid)
  RETURNS jsonb[] AS
  'provsql','table_rows_to_jsonb' LANGUAGE C STRICT;

CREATE OR REPLACE FUNCTION identify_token(
  token UUID, OUT table_name regclass, OUT nb_columns integer) AS
$$
DECLARE
  t RECORD;
  found uuid;
BEGIN
  table_name:=NULL;
  nb_columns:=-1;
  FOR t IN
    SELECT pg_namespace.nspname, relname, attrelid,
      (SELECT count(*) FROM pg_attribute a2 WHERE a2.attrelid=a1.attrelid AND attnum>0 AND atttypid<>0)-1 c
    FROM pg_attribute a1 JOIN pg_class ON attrelid=pg_class.oid
                        JOIN pg_namespace ON relnamespace=pg_namespace.oid
    WHERE atttypid='pg_catalog.uuid'::regtype AND relkind='r'
                                     AND nspname<>'provsql'
                                     AND attname='provsql'
  LOOP
    -- Qualified by its schema, which need not be on the search_path.  A
    -- table another session drops, or removes the provenance of, between the
    -- catalog read and the query is skipped rather than failing the lookup;
    -- so is one another session holds exclusively (a DROP, an ALTER under
    -- way): waiting for it, while holding the tables read so far, could
    -- deadlock with a statement dropping several of them.  So are the tables
    -- that the user cannot read.
    BEGIN
      EXECUTE format('LOCK TABLE %I.%I IN ACCESS SHARE MODE NOWAIT',
                     t.nspname, t.relname);
      EXECUTE format('SELECT provsql FROM %I.%I WHERE provsql=%L LIMIT 1',
                     t.nspname, t.relname, token) INTO found;
    EXCEPTION WHEN undefined_table OR undefined_column
                   OR lock_not_available OR insufficient_privilege THEN
      CONTINUE;
    END;
    IF found IS NOT NULL THEN
      table_name:=t.attrelid::regclass;
      nb_columns:=t.c;
      EXIT;
    END IF;
  END LOOP;
END
$$ LANGUAGE plpgsql STRICT;

CREATE OR REPLACE FUNCTION resolve_input(uuid UUID)
  RETURNS TABLE(relation regclass, row_data JSONB) AS
$$
DECLARE
  t RECORD;
  rd  JSONB;
BEGIN
  FOR t IN
    SELECT c.oid::regclass AS regc, ns.nspname, c.relname
    FROM pg_attribute a
         JOIN pg_class c ON a.attrelid = c.oid
         JOIN pg_namespace ns ON c.relnamespace = ns.oid
    WHERE a.attname = 'provsql'
      AND a.atttypid = 'pg_catalog.uuid'::regtype
      AND c.relkind = 'r'
      AND ns.nspname <> 'provsql'
      AND a.attnum > 0
  LOOP
    -- A table another session drops, removes the provenance of, or holds
    -- exclusively is skipped, as well as one the user cannot read (see
    -- identify_token).
    BEGIN
      EXECUTE format('LOCK TABLE %I.%I IN ACCESS SHARE MODE NOWAIT',
                     t.nspname, t.relname);
      FOREACH rd IN ARRAY
        coalesce(provsql.table_rows_to_jsonb(t.regc, uuid), '{}')
      LOOP
        relation := t.regc;
        row_data := rd - 'provsql';
        RETURN NEXT;
      END LOOP;
    EXCEPTION WHEN undefined_table OR undefined_column
                   OR lock_not_available OR insufficient_privilege THEN
      CONTINUE;
    END;
  END LOOP;
END
$$ LANGUAGE plpgsql ROWS 1 VOLATILE;

-- ----------------------------------------------------------------------
-- 5. Data modification tracking (PostgreSQL 14+)
-- ----------------------------------------------------------------------

DO $do$
BEGIN
  IF current_setting('server_version_num')::int < 140000 THEN
    RETURN;
  END IF;

  EXECUTE $sql$
ALTER TABLE update_provenance ENABLE ROW LEVEL SECURITY;
  $sql$;
  IF NOT EXISTS (SELECT 1 FROM pg_policy
                 WHERE polrelid = 'provsql.update_provenance'::regclass
                   AND polname = 'own_statements') THEN
  EXECUTE $sql$
CREATE POLICY own_statements ON update_provenance FOR SELECT
  USING (username = current_user);
  $sql$;
  END IF;
  EXECUTE $sql$
GRANT SELECT ON update_provenance, time_validity_view TO PUBLIC;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION statement_user() RETURNS text AS
$$
  SELECT CASE pg_catalog.current_setting('role')
           WHEN 'none' THEN session_user::text
           ELSE pg_catalog.current_setting('role') END
$$ LANGUAGE sql STABLE;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION transaction_token()
RETURNS uuid
LANGUAGE plpgsql SET search_path=provsql,pg_temp SECURITY DEFINER
AS $$
DECLARE
  tok text;
  new_tok uuid;
  query_text text;
BEGIN
  tok := current_setting('provsql.transaction_token', true);
  IF tok IS NOT NULL AND tok <> '' THEN
    RETURN tok::uuid;
  END IF;

  new_tok := pg_catalog.gen_random_uuid();
  PERFORM create_gate(new_tok, 'update');
  PERFORM set_config('provsql.transaction_token', new_tok::text, true);

  -- A transaction has no query text of its own: query is left NULL, so
  -- looking a statement up by its text finds the statement and not the
  -- transaction that carried it.
  query_text := NULL;

  -- The transaction's own validity is the universal range, the
  -- multiplicative identity of the temporal m-semiring: it is a factor of
  -- every effect of the transaction, and what a tuple is valid for is the
  -- statement's business, not the transaction's.  Giving it a real
  -- interval would intersect it into every one of them.
  INSERT INTO update_provenance(provsql, query, query_type, username, ts,
                                valid_time, xid)
  VALUES (new_tok, query_text, 'TRANSACTION', statement_user(),
          CURRENT_TIMESTAMP, '{(,)}'::tstzmultirange,
          pg_current_xact_id());

  RETURN new_tok;
END;
$$;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION record_statement(
  type query_type_enum, replaced uuid DEFAULT NULL)
RETURNS uuid
LANGUAGE plpgsql SET search_path=provsql,pg_temp SECURITY DEFINER
AS $$
DECLARE
  statement_token uuid := pg_catalog.gen_random_uuid();
  query_text text;
  validity tstzmultirange;
BEGIN
  IF replaced IS NULL THEN
    SELECT query
    INTO query_text
    FROM pg_stat_activity
    WHERE pid = pg_backend_pid();
    validity := tstzmultirange(tstzrange(CURRENT_TIMESTAMP, NULL));
  ELSE
    SELECT query, valid_time
    INTO query_text, validity
    FROM update_provenance
    WHERE provsql = replaced
      AND (username = statement_user()
           OR (SELECT rolsuper FROM pg_roles WHERE rolname = statement_user()))
    LIMIT 1;
    IF NOT FOUND THEN
      RAISE EXCEPTION '% is not recorded in update_provenance', replaced;
    END IF;
  END IF;

  PERFORM create_gate(statement_token, 'update');
  INSERT INTO update_provenance (provsql, query, query_type, username, ts,
                                 valid_time, xid, tx_token)
  VALUES (statement_token, query_text, type, statement_user(),
          CURRENT_TIMESTAMP, validity, pg_current_xact_id(),
          transaction_token());

  RETURN statement_token;
END;
$$;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION rewrite_provenance(
  rel oid, old_token uuid, new_token uuid)
  RETURNS void AS
  'provsql','rewrite_provenance' LANGUAGE C STRICT;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION can_rewrite_provenance(rel regclass)
RETURNS boolean
LANGUAGE plpgsql
AS $$
BEGIN
  IF has_table_privilege(rel, 'SELECT') AND has_table_privilege(rel, 'UPDATE') THEN
    RETURN true;
  END IF;
  IF has_table_privilege(rel, 'INSERT, UPDATE, DELETE') THEN
    RAISE WARNING 'provenance of % left unchanged: this requires the SELECT and UPDATE privileges', rel;
  END IF;
  RETURN false;
END;
$$;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION stamp_commit_time()
  RETURNS trigger AS
$$
DECLARE
  now_ts timestamptz := clock_timestamp();
BEGIN
  -- Has the rights to write the log: must not serve as a trigger elsewhere.
  IF TG_RELID <> 'provsql.update_provenance'::regclass THEN
    RAISE EXCEPTION 'stamp_commit_time only applies to provsql.update_provenance';
  END IF;
  UPDATE update_provenance
     SET ts = now_ts,
         valid_time = CASE WHEN query_type IN ('TRANSACTION', 'REPLACE')
                           THEN valid_time
                           ELSE tstzmultirange(tstzrange(now_ts, NULL)) END
   WHERE provsql = NEW.provsql;
  RETURN NULL;
END;
$$ LANGUAGE plpgsql SET search_path=provsql,pg_temp SECURITY DEFINER;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION delete_statement_trigger()
  RETURNS TRIGGER AS
  'provsql','delete_statement_trigger' LANGUAGE C;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION delete_statement_trigger_body()
  RETURNS TRIGGER AS
$$
DECLARE
  delete_token UUID;
  old_token UUID;
  new_token UUID;
  r RECORD;
  tx_token UUID;
  enable_trigger BOOL;
BEGIN
  enable_trigger := current_setting('provsql.update_provenance', true);
  IF enable_trigger = 'f' THEN
    RETURN NULL;
  END IF;
  delete_token := record_statement('DELETE');
  tx_token := transaction_token();

  -- The effect this statement has on a row names both the statement and
  -- the transaction it belongs to, so undo() can reverse either.
  delete_token := provenance_times(tx_token, delete_token);

  PERFORM set_config('provsql.update_provenance', 'off', true);
  EXECUTE format('INSERT INTO %I.%I SELECT * FROM OLD_TABLE;', TG_TABLE_SCHEMA, TG_TABLE_NAME);
  PERFORM set_config('provsql.update_provenance', 'on', true);

  FOR r IN (SELECT * FROM OLD_TABLE) LOOP
    old_token := r.provsql;
    new_token := provenance_monus(old_token, delete_token);

    PERFORM set_config('provsql.update_provenance', 'off', true);
    EXECUTE format('UPDATE %I.%I SET provsql = $1 WHERE provsql = $2;', TG_TABLE_SCHEMA, TG_TABLE_NAME)
    USING new_token, old_token;
    PERFORM set_config('provsql.update_provenance', 'on', true);
  END LOOP;

  RETURN NULL;
END
$$ LANGUAGE plpgsql SET search_path=provsql,pg_temp;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION insert_statement_trigger()
  RETURNS TRIGGER AS
  'provsql','insert_statement_trigger' LANGUAGE C;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION insert_statement_trigger_body()
  RETURNS TRIGGER AS
$$
DECLARE
  insert_token UUID;
  old_token UUID;
  new_token UUID;
  r RECORD;
  tx_token UUID;
  enable_trigger BOOL;
BEGIN
  enable_trigger := current_setting('provsql.update_provenance', true);
  IF enable_trigger = 'f' THEN
    RETURN NULL;
  END IF;

  insert_token := record_statement('INSERT');
  tx_token := transaction_token();

  -- The effect this statement has on a row names both the statement and
  -- the transaction it belongs to, so undo() can reverse either.
  insert_token := provenance_times(tx_token, insert_token);

  FOR r IN (SELECT * FROM NEW_TABLE) LOOP
    old_token := r.provsql;
    new_token := provenance_times(old_token, insert_token);
    PERFORM set_config('provsql.update_provenance', 'off', true);
    EXECUTE format('UPDATE %I.%I SET provsql = $1 WHERE provsql = $2;', TG_TABLE_SCHEMA, TG_TABLE_NAME)
    USING new_token, old_token;
    PERFORM set_config('provsql.update_provenance', 'on', true);
  END LOOP;

  RETURN NULL;
END
$$ LANGUAGE plpgsql SET search_path=provsql,pg_temp;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION update_statement_trigger()
  RETURNS TRIGGER AS
  'provsql','update_statement_trigger' LANGUAGE C;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION update_statement_trigger_body()
  RETURNS TRIGGER AS
$$
DECLARE
  update_token UUID;
  old_token UUID;
  new_token UUID;
  r RECORD;
  tx_token UUID;
  enable_trigger BOOL;
BEGIN
  enable_trigger := current_setting('provsql.update_provenance', true);
  IF enable_trigger = 'f' THEN
    RETURN NULL;
  END IF;
  update_token := record_statement('UPDATE');
  tx_token := transaction_token();

  -- The effect this statement has on a row names both the statement and
  -- the transaction it belongs to, so undo() can reverse either.
  update_token := provenance_times(tx_token, update_token);

  FOR r IN (SELECT * FROM NEW_TABLE) LOOP
    old_token := r.provsql;
    new_token := provenance_times(old_token, update_token);

    PERFORM set_config('provsql.update_provenance', 'off', true);
    EXECUTE format('UPDATE %I.%I SET provsql = $1 WHERE provsql = $2;', TG_TABLE_SCHEMA, TG_TABLE_NAME)
    USING new_token, old_token;
    PERFORM set_config('provsql.update_provenance', 'on', true);
  END LOOP;

  PERFORM set_config('provsql.update_provenance', 'off', true);
  EXECUTE format('INSERT INTO %I.%I SELECT * FROM OLD_TABLE;', TG_TABLE_SCHEMA, TG_TABLE_NAME);
  PERFORM set_config('provsql.update_provenance', 'on', true);

  FOR r IN (SELECT * FROM OLD_TABLE) LOOP
    old_token := r.provsql;
    new_token := provenance_monus(old_token, update_token);

    PERFORM set_config('provsql.update_provenance', 'off', true);
    EXECUTE format('UPDATE %I.%I SET provsql = $1 WHERE provsql = $2;', TG_TABLE_SCHEMA, TG_TABLE_NAME)
    USING new_token, old_token;
    PERFORM set_config('provsql.update_provenance', 'on', true);
  END LOOP;

  RETURN NULL;
END
$$ LANGUAGE plpgsql SET search_path=provsql,pg_temp;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION undo(
  c uuid
)
RETURNS uuid
LANGUAGE plpgsql
AS $$
DECLARE
  undone_query text;
  undo_token uuid;
  schema_rec RECORD;
  table_rec RECORD;
  row_rec RECORD;
  new_x uuid;
  tracking text := current_setting('provsql.update_provenance');
BEGIN
  -- Test for the row, not for its query text: a TRANSACTION row has no
  -- query of its own, and undoing a whole transaction is exactly what it
  -- is there for.
  SELECT query INTO undone_query
  FROM update_provenance
  WHERE provsql = c
  LIMIT 1;

  IF NOT FOUND THEN
    RAISE NOTICE 'Unable to find % in update_provenance', c;
    RETURN c;
  END IF;

  undo_token := record_statement('UNDO');

  -- Off for the rewriting below, then back to what it was, for this
  -- transaction only: a session-level change would outlive it.
  PERFORM set_config('provsql.update_provenance', 'off', true);

  FOR schema_rec IN
    SELECT nspname
    FROM pg_namespace
    WHERE nspname NOT IN ('pg_catalog','information_schema','pg_toast','pg_temp_1','pg_toast_temp_1')
  LOOP
    FOR table_rec IN
      EXECUTE format('SELECT tablename AS tname FROM pg_tables WHERE schemaname = %L', schema_rec.nspname)
    LOOP
      IF EXISTS (
        SELECT 1
        FROM information_schema.columns
        WHERE table_schema = schema_rec.nspname
          AND table_name = table_rec.tname
          AND table_name <> 'update_provenance'
          AND column_name = 'provsql'
          AND data_type = 'uuid'
      ) AND can_rewrite_provenance(
              format('%I.%I', schema_rec.nspname, table_rec.tname)::regclass) THEN
        FOR row_rec IN
          EXECUTE format('SELECT provsql AS x FROM %I.%I', schema_rec.nspname, table_rec.tname)
        LOOP
          new_x := replace_the_circuit(row_rec.x, c, undo_token);
          PERFORM rewrite_provenance(
            format('%I.%I', schema_rec.nspname, table_rec.tname)::regclass,
            row_rec.x, new_x);
        END LOOP;
      END IF;
    END LOOP;
  END LOOP;

  PERFORM set_config('provsql.update_provenance', tracking, true);

  RETURN undo_token;
END;
$$;
  $sql$;

  EXECUTE $sql$
CREATE OR REPLACE FUNCTION replace_update(
  old uuid,
  p double precision
)
RETURNS uuid
LANGUAGE plpgsql
AS $$
DECLARE
  new_token uuid;
  schema_rec RECORD;
  table_rec RECORD;
  row_rec RECORD;
  new_x uuid;
  tracking text := current_setting('provsql.update_provenance');
BEGIN
  IF old IS NULL OR p IS NULL THEN
    RAISE EXCEPTION 'replace_update: neither argument may be NULL';
  END IF;
  IF get_gate_type(old) <> 'update' THEN
    RAISE EXCEPTION 'replace_update: % is not an update gate', old
      USING HINT = 'Use provsql.replace_input() for a tuple''s own input gate.';
  END IF;

  -- The modification keeps its time: only its probability changes, and the
  -- rows will carry the new gate in place of the old one.
  new_token := record_statement('REPLACE', old);
  PERFORM set_prob(new_token, p);

  -- Off for the rewriting below, then back to what it was, for this
  -- transaction only: a session-level change would outlive it.
  PERFORM set_config('provsql.update_provenance', 'off', true);

  FOR schema_rec IN
    SELECT nspname
    FROM pg_namespace
    WHERE nspname NOT IN ('pg_catalog','information_schema','pg_toast','pg_temp_1','pg_toast_temp_1')
  LOOP
    FOR table_rec IN
      EXECUTE format('SELECT tablename AS tname FROM pg_tables WHERE schemaname = %L', schema_rec.nspname)
    LOOP
      IF EXISTS (
        SELECT 1
        FROM information_schema.columns
        WHERE table_schema = schema_rec.nspname
          AND table_name = table_rec.tname
          AND table_name <> 'update_provenance'
          AND column_name = 'provsql'
          AND data_type = 'uuid'
      ) AND can_rewrite_provenance(
              format('%I.%I', schema_rec.nspname, table_rec.tname)::regclass) THEN
        FOR row_rec IN
          EXECUTE format('SELECT provsql AS x FROM %I.%I', schema_rec.nspname, table_rec.tname)
        LOOP
          new_x := substitute_gate(row_rec.x, old, new_token);
          IF new_x <> row_rec.x THEN
            PERFORM rewrite_provenance(
              format('%I.%I', schema_rec.nspname, table_rec.tname)::regclass,
              row_rec.x, new_x);
          END IF;
        END LOOP;
      END IF;
    END LOOP;
  END LOOP;

  PERFORM set_config('provsql.update_provenance', tracking, true);

  RETURN new_token;
END;
$$;
  $sql$;
END
$do$;

-- ----------------------------------------------------------------------
-- 6. Hints on costs for the planner (ROWS 1 for resolve_input is above)
-- ----------------------------------------------------------------------

ALTER FUNCTION get_gate_type(uuid) COST 100;
ALTER FUNCTION get_children(uuid) COST 100;
ALTER FUNCTION get_prob(uuid) COST 100;
ALTER FUNCTION get_infos(uuid) COST 100;
ALTER FUNCTION get_extra(uuid) COST 100;
ALTER FUNCTION probability_is_set(uuid) COST 100;
ALTER FUNCTION probability_bounds(uuid) COST 100;
ALTER FUNCTION provenance_evaluate_compiled(uuid, regclass, text, anyelement)
  COST 100;
ALTER FUNCTION provenance_evaluate(uuid, regclass, anyelement, regproc, regproc, regproc, regproc)
  COST 100;
ALTER FUNCTION provenance_evaluate_tropical_paths(uuid, regclass, regclass)
  COST 100;
ALTER FUNCTION provenance_evaluate_best_path(uuid, regclass, regclass) COST 100;

ALTER FUNCTION probability_evaluate(uuid, text, text) COST 1000;
ALTER FUNCTION probability(uuid, text, text) COST 1000;
ALTER FUNCTION shapley(uuid, uuid, text, text, boolean) COST 1000;
ALTER FUNCTION expected(anyelement, uuid, text, text) COST 1000;
ALTER FUNCTION variance(anyelement, uuid, text, text) COST 1000;
ALTER FUNCTION stddev(random_variable, uuid) COST 1000;
ALTER FUNCTION moment(anyelement, integer, uuid, text, text) COST 1000;
ALTER FUNCTION central_moment(anyelement, integer, uuid, text, text) COST 1000;
ALTER FUNCTION quantile(anyelement, double precision, uuid, text, text) COST 1000;
ALTER FUNCTION covariance(random_variable, random_variable, uuid) COST 1000;
ALTER FUNCTION correlation(random_variable, random_variable, uuid) COST 1000;
ALTER FUNCTION entropy(random_variable, uuid) COST 1000;
ALTER FUNCTION kl(random_variable, random_variable) COST 1000;
ALTER FUNCTION mutual_information(random_variable, random_variable) COST 1000;
ALTER FUNCTION shapley_all_vars(uuid, text, text, boolean) COST 1000;
ALTER FUNCTION compile_to_ddnnf(uuid, text) COST 1000;
ALTER FUNCTION compile_to_ddnnf_dot(uuid, text) COST 1000;

-- ----------------------------------------------------------------------
-- 7. ANALYZE of random_variable and agg_token columns
-- ----------------------------------------------------------------------

CREATE OR REPLACE FUNCTION token_typanalyze(internal)
  RETURNS boolean
  AS 'provsql','token_typanalyze' LANGUAGE C STRICT;

DO $do$
BEGIN
  IF current_setting('server_version_num')::int >= 130000 THEN
    EXECUTE 'ALTER TYPE random_variable SET (ANALYZE = token_typanalyze)';
    EXECUTE 'ALTER TYPE agg_token SET (ANALYZE = token_typanalyze)';
  ELSE
    -- ALTER TYPE ... SET does not exist before PostgreSQL 13.
    UPDATE pg_catalog.pg_type
    SET typanalyze = 'token_typanalyze(internal)'::regprocedure
    WHERE oid IN ('random_variable'::regtype, 'agg_token'::regtype);
  END IF;
END
$do$;

SELECT reset_constants_cache();
