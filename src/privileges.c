/**
 * @file privileges.c
 * @brief Running SQL with the rights of another role, for ordinary users.
 *
 * ProvSQL keeps metadata in tables of its own schema, which ordinary users
 * cannot write, and has triggers that modify tables of the users: those it
 * tracks, and their provenance mappings.  None of the code that handles these
 * may run with the rights of the owner of the extension, a superuser: it would
 * run what users define (triggers, casts, operators) with them.  Hence the
 * rules that this file implements:
 *
 * - the metadata is written by fixed statements, run as the owner of the
 *   extension (@c provsql_run_as_owner), once the function that asks for it
 *   has checked the rights of its caller (@c provsql_check_owner);
 * - the triggers on a tracked table run with the rights of the owner of the
 *   table, as those of a foreign key do, whoever modifies it;
 * - a mapping is extended with the rights of the owner of the mapping.
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/skey.h"
#if PG_VERSION_NUM >= 120000
#include "access/table.h"
#else
#include "access/heapam.h"
#define table_open(r, l)  heap_open((r), (l))
#define table_close(r, l) heap_close((r), (l))
#endif
#include "catalog/namespace.h"
#include "catalog/pg_class.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_type.h"
#include "commands/trigger.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "parser/parse_func.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"

#include "provsql_utils.h"
#include "privileges.h"

/**
 * @brief Run @p sql through SPI as @p userid, under @p search_path.
 *
 * Taking the rights of another user is done without the row-level security that
 * this user forces on their own tables (see @c run_trigger_as_table_owner).
 *
 * On error, PostgreSQL restores the user and the settings along with the
 * (sub)transaction.
 *
 * @param result  If non-null, receives the value that @p sql, a query, returns:
 *                a single one, of a type passed by reference; 0 if NULL.
 */
static void run_as(Oid userid, const char *search_path, const char *sql,
                   int nargs, Oid *argtypes, Datum *values, const char *nulls,
                   Datum *result)
{
  Oid save_userid;
  int save_sec_context;
  int save_nestlevel;
  int rc;

  GetUserIdAndSecContext(&save_userid, &save_sec_context);
  SetUserIdAndSecContext(userid,
                         save_sec_context | SECURITY_LOCAL_USERID_CHANGE
                         | (userid == save_userid ? 0 : SECURITY_NOFORCE_RLS));
  save_nestlevel = NewGUCNestLevel();
  (void) set_config_option("search_path", search_path, PGC_USERSET,
                           PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);

  if(SPI_connect() != SPI_OK_CONNECT)
    provsql_error("Cannot connect to SPI");
  rc = SPI_execute_with_args(sql, nargs, argtypes, values, nulls, false, 0);
  if(rc < 0)
    provsql_error("Cannot execute '%s' (SPI code %d)", sql, rc);
  if(result != NULL) {
    bool isnull = true;
    if(SPI_processed == 1)
      *result = SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1,
                              &isnull);
    *result = isnull ? (Datum) 0 : SPI_datumTransfer(*result, false, -1);
  }
  SPI_finish();

  AtEOXact_GUC(true, save_nestlevel);
  SetUserIdAndSecContext(save_userid, save_sec_context);
}

void provsql_run_as_owner(const char *sql, int nargs, Oid *argtypes,
                          Datum *values)
{
  Oid       nsp = get_namespace_oid("provsql", false);
  HeapTuple tup = SearchSysCache1(NAMESPACEOID, ObjectIdGetDatum(nsp));
  Oid       owner;

  if(!HeapTupleIsValid(tup))
    provsql_error("schema provsql does not exist");
  owner = ((Form_pg_namespace) GETSTRUCT(tup))->nspowner;
  ReleaseSysCache(tup);

  run_as(owner, "pg_catalog, pg_temp", sql, nargs, argtypes, values, NULL,
         NULL);
}

/** @brief Whether the current user owns the existing relation @p relid. */
static bool owns_relation(Oid relid)
{
#if PG_VERSION_NUM >= 160000
  return object_ownercheck(RelationRelationId, relid, GetUserId());
#else
  return pg_class_ownercheck(relid, GetUserId());
#endif
}

void provsql_check_owner(Oid relid, bool missing_ok)
{
  if(superuser())
    return;
  if(!SearchSysCacheExists1(RELOID, ObjectIdGetDatum(relid))) {
    if(missing_ok)
      return;
    ereport(ERROR,
            (errcode(ERRCODE_UNDEFINED_TABLE),
             errmsg("relation with OID %u does not exist", relid)));
  }
  if(!owns_relation(relid))
#if PG_VERSION_NUM >= 110000
    aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_TABLE, get_rel_name(relid));
#else
    aclcheck_error(ACLCHECK_NOT_OWNER, ACL_KIND_CLASS, get_rel_name(relid));
#endif
}

PG_FUNCTION_INFO_V1(register_provenance_mapping);
/**
 * @brief Record that a table is a provenance mapping of another one.
 *
 * The rows of the source table will add some to the mapping: the caller must
 * own both.
 */
Datum register_provenance_mapping(PG_FUNCTION_ARGS)
{
  Oid   argtypes[4] = { OIDOID, OIDOID, NAMEOID, BOOLOID };
  Datum values[4];

  provsql_check_owner(PG_GETARG_OID(0), false);
  provsql_check_owner(PG_GETARG_OID(1), false);

  for(int i = 0; i < 4; ++i)
    values[i] = PG_GETARG_DATUM(i);
  provsql_run_as_owner(
    "INSERT INTO provsql.provenance_mapping_registry"
    "(mapping, source, attribute, maintained) VALUES ($1, $2, $3, $4) "
    "ON CONFLICT (mapping) DO UPDATE SET source = EXCLUDED.source, "
    "attribute = EXCLUDED.attribute, maintained = EXCLUDED.maintained",
    4, argtypes, values);

  PG_RETURN_VOID();
}

/**
 * @brief The table that @p mapping is registered as a mapping of, or
 *        @c InvalidOid.
 *
 * Reads the index directly rather than through SPI, for it is called for each
 * row that is inserted in the table.
 */
static Oid registered_source(Oid mapping)
{
  Oid         nsp = get_namespace_oid("provsql", false);
  Oid         index = get_relname_relid("provenance_mapping_registry_pkey", nsp);
  Relation    rel = table_open(
    get_relname_relid("provenance_mapping_registry", nsp), AccessShareLock);
  ScanKeyData skey;
  SysScanDesc scan;
  HeapTuple   tup;
  Oid         source = InvalidOid;

  /* Columns 1 and 2: mapping, source */
  ScanKeyInit(&skey, 1, BTEqualStrategyNumber, F_OIDEQ,
              ObjectIdGetDatum(mapping));
  scan = systable_beginscan(rel, index, OidIsValid(index), NULL, 1, &skey);
  if(HeapTupleIsValid(tup = systable_getnext(scan))) {
    bool  isnull;
    Datum d = heap_getattr(tup, 2, RelationGetDescr(rel), &isnull);
    if(!isnull)
      source = DatumGetObjectId(d);
  }
  systable_endscan(scan);
  table_close(rel, AccessShareLock);
  return source;
}

/**
 * @brief Run an @c INSERT into mapping @p mapping as its owner.
 *
 * @p format has a @c %s for each occurrence of the name of the mapping, at
 * most two.  The mapping must be registered as one of @p source, whose owner,
 * which @c provenance_guard runs as, is the only one to do so.
 */
static void insert_into_mapping(Oid mapping, Oid source, const char *format,
                                int nargs, Oid *argtypes, Datum *values,
                                const char *nulls)
{
  HeapTuple tup;
  Oid       owner;
  char     *name, *sql;

  provsql_check_owner(source, false);
  if(registered_source(mapping) != source)
    ereport(ERROR,
            (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
             errmsg("not a registered provenance mapping of this table")));

  tup = SearchSysCache1(RELOID, ObjectIdGetDatum(mapping));
  if(!HeapTupleIsValid(tup))
    provsql_error("mapping table with OID %u does not exist", mapping);
  owner = ((Form_pg_class) GETSTRUCT(tup))->relowner;
  name = quote_qualified_identifier(
    get_namespace_name(((Form_pg_class) GETSTRUCT(tup))->relnamespace),
    NameStr(((Form_pg_class) GETSTRUCT(tup))->relname));
  ReleaseSysCache(tup);

  sql = psprintf(format, name, name);
  run_as(owner, "provsql, pg_temp, public", sql, nargs, argtypes, values,
         nulls, NULL);
}

/** @brief The owner of the existing relation @p relid. */
static Oid relation_owner(Oid relid)
{
  HeapTuple tup = SearchSysCache1(RELOID, ObjectIdGetDatum(relid));
  Oid       owner;

  if(!HeapTupleIsValid(tup))
    provsql_error("relation with OID %u does not exist", relid);
  owner = ((Form_pg_class) GETSTRUCT(tup))->relowner;
  ReleaseSysCache(tup);
  return owner;
}

PG_FUNCTION_INFO_V1(extend_mapping);
/**
 * @brief Add the (value, token) of a new row to a maintained mapping.
 *
 * The owner of the source table may change the type of the mapped column.  The
 * values are then converted to that of the mapping, unless the mapping belongs
 * to somebody else: a conversion that the owner of the table defined must not
 * run with the rights of the owner of the mapping.
 */
Datum extend_mapping(PG_FUNCTION_ARGS)
{
  Oid   argtypes[2] = { get_fn_expr_argtype(fcinfo->flinfo, 2), UUIDOID };
  Datum values[2] = { (Datum) 0, (Datum) 0 };
  char  nulls[2] = { ' ', ' ' };

  if(PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(3))
    provsql_error("Invalid NULL value passed to extend_mapping");
  if(PG_ARGISNULL(2))
    nulls[0] = 'n';
  else
    values[0] = PG_GETARG_DATUM(2);
  values[1] = PG_GETARG_DATUM(3);

  if(get_atttype(PG_GETARG_OID(0), get_attnum(PG_GETARG_OID(0), "value"))
     != argtypes[0]
     && relation_owner(PG_GETARG_OID(0)) != relation_owner(PG_GETARG_OID(1)))
    ereport(ERROR,
            (errcode(ERRCODE_DATATYPE_MISMATCH),
             errmsg("cannot extend provenance mapping %s: "
                    "the type of the mapped column has changed",
                    get_rel_name(PG_GETARG_OID(0))),
             errhint("The mapping belongs to another user, who must create it "
                     "again.")));

  insert_into_mapping(PG_GETARG_OID(0), PG_GETARG_OID(1),
                      "INSERT INTO %s(value, provenance) VALUES ($1, $2)",
                      2, argtypes, values, nulls);
  PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(carry_mapping);
/** @brief Give a token the values that the one it replaces has in a mapping. */
Datum carry_mapping(PG_FUNCTION_ARGS)
{
  Oid   argtypes[2] = { UUIDOID, UUIDOID };
  Datum values[2];

  values[0] = PG_GETARG_DATUM(2);
  values[1] = PG_GETARG_DATUM(3);
  insert_into_mapping(PG_GETARG_OID(0), PG_GETARG_OID(1),
                      "INSERT INTO %s(value, provenance) "
                      "SELECT value, $2 FROM %s WHERE provenance = $1",
                      2, argtypes, values, NULL);
  PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(rewrite_provenance);
/**
 * @brief Replace a token in the @c provsql column of a table, as the owner of
 *        the table.
 *
 * @c undo and @c replace_update do so in all the tables that the user may
 * modify, all of them for a superuser: the triggers on these must not run with
 * the rights of that user, who did not choose the tables.
 */
Datum rewrite_provenance(PG_FUNCTION_ARGS)
{
  Oid       relid = PG_GETARG_OID(0);
  Oid       argtypes[2] = { UUIDOID, UUIDOID };
  Datum     values[2];
  HeapTuple tup;
  Oid       owner;
  char     *name;

  tup = SearchSysCache1(RELOID, ObjectIdGetDatum(relid));
  if(!HeapTupleIsValid(tup))
    provsql_error("table with OID %u does not exist", relid);
  owner = ((Form_pg_class) GETSTRUCT(tup))->relowner;
  name = quote_qualified_identifier(
    get_namespace_name(((Form_pg_class) GETSTRUCT(tup))->relnamespace),
    NameStr(((Form_pg_class) GETSTRUCT(tup))->relname));
  ReleaseSysCache(tup);

  if(pg_class_aclcheck(relid, GetUserId(), ACL_SELECT) != ACLCHECK_OK
     || pg_class_aclcheck(relid, GetUserId(), ACL_UPDATE) != ACLCHECK_OK)
    ereport(ERROR,
            (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
             errmsg("permission denied for table %s", name)));

  values[0] = PG_GETARG_DATUM(1);
  values[1] = PG_GETARG_DATUM(2);
  run_as(owner, "provsql, pg_temp, public",
         psprintf("UPDATE %s SET provsql = $2 WHERE provsql = $1", name),
         2, argtypes, values, NULL, NULL);
  PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(table_rows_to_jsonb);
/**
 * @brief @c to_jsonb of the rows of a table that have a given token.
 *
 * The rows are read with the rights of the current user, and converted with
 * those of the owner of the table, who chose the types of its columns: these
 * may define their conversion.  NULL if there is no such row.
 */
Datum table_rows_to_jsonb(PG_FUNCTION_ARGS)
{
  Oid       relid = PG_GETARG_OID(0);
  Oid       argtypes[1] = { UUIDOID };
  Datum     values[1] = { PG_GETARG_DATUM(1) };
  Datum     rows, result = (Datum) 0;
  HeapTuple tup;
  Oid       owner, array_type;
  char     *name;
  int       save_nestlevel;

  tup = SearchSysCache1(RELOID, ObjectIdGetDatum(relid));
  if(!HeapTupleIsValid(tup))
    ereport(ERROR,
            (errcode(ERRCODE_UNDEFINED_TABLE),
             errmsg("relation with OID %u does not exist", relid)));
  owner = ((Form_pg_class) GETSTRUCT(tup))->relowner;
  array_type = get_array_type(((Form_pg_class) GETSTRUCT(tup))->reltype);
  name = quote_qualified_identifier(
    get_namespace_name(((Form_pg_class) GETSTRUCT(tup))->relnamespace),
    NameStr(((Form_pg_class) GETSTRUCT(tup))->relname));
  ReleaseSysCache(tup);

  /* The rows as they are, without the provenance of the query */
  save_nestlevel = NewGUCNestLevel();
  (void) set_config_option("provsql.active", "off", PGC_USERSET,
                           PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);

  run_as(GetUserId(), "provsql, pg_temp, public",
         psprintf("SELECT pg_catalog.array_agg(t) FROM %s AS t "
                  "WHERE t.provsql = $1", name),
         1, argtypes, values, NULL, &rows);
  if(rows != (Datum) 0) {
    argtypes[0] = array_type;
    values[0] = rows;
    run_as(owner, "provsql, pg_temp, public",
           "SELECT pg_catalog.array_agg(pg_catalog.to_jsonb(r)) "
           "FROM pg_catalog.unnest($1) AS r",
           1, argtypes, values, NULL, &result);
  }

  AtEOXact_GUC(true, save_nestlevel);

  if(result == (Datum) 0)
    PG_RETURN_NULL();
  PG_RETURN_DATUM(result);
}

/**
 * @brief Run trigger function @c provsql.<body> as the owner of the table that
 *        the trigger is on.
 *
 * As for a foreign key, the policies that the owner has imposed on themselves
 * (@c FORCE @c ROW @c LEVEL @c SECURITY) do not apply: they would hide rows
 * whose provenance has to be updated.
 */
static Datum run_trigger_as_table_owner(FunctionCallInfo fcinfo,
                                        const char *body)
{
  FmgrInfo *flinfo;
  Oid       save_userid;
  int       save_sec_context;
  Datum     result;

  if(!CALLED_AS_TRIGGER(fcinfo))
    provsql_error("%s: not called as a trigger", body);

  flinfo = (FmgrInfo *) fcinfo->flinfo->fn_extra;
  if(flinfo == NULL) {
    Oid funcid = LookupFuncName(
      list_make2(makeString(pstrdup("provsql")), makeString(pstrdup(body))),
      0, NULL, false);
    flinfo = MemoryContextAlloc(fcinfo->flinfo->fn_mcxt, sizeof(FmgrInfo));
    fmgr_info_cxt(funcid, flinfo, fcinfo->flinfo->fn_mcxt);
    fcinfo->flinfo->fn_extra = flinfo;
  }

  GetUserIdAndSecContext(&save_userid, &save_sec_context);
  SetUserIdAndSecContext(
    ((TriggerData *) fcinfo->context)->tg_relation->rd_rel->relowner,
    save_sec_context | SECURITY_LOCAL_USERID_CHANGE | SECURITY_NOFORCE_RLS);
  {
#if PG_VERSION_NUM >= 120000
    LOCAL_FCINFO(call, 0);
#else
    FunctionCallInfoData call_data;
    FunctionCallInfo call = &call_data;
#endif
    InitFunctionCallInfoData(*call, flinfo, 0, InvalidOid,
                             fcinfo->context, fcinfo->resultinfo);
    result = FunctionCallInvoke(call);
    fcinfo->isnull = call->isnull;
  }
  SetUserIdAndSecContext(save_userid, save_sec_context);

  return result;
}

/** @brief Define trigger function @p name, which runs @p name@c _body. */
#define TABLE_OWNER_TRIGGER(name)                               \
  PG_FUNCTION_INFO_V1(name);                                    \
  Datum name(PG_FUNCTION_ARGS)                                  \
  {                                                             \
    return run_trigger_as_table_owner(fcinfo, #name "_body");   \
  }

TABLE_OWNER_TRIGGER(provenance_guard)
TABLE_OWNER_TRIGGER(insert_statement_trigger)
TABLE_OWNER_TRIGGER(update_statement_trigger)
TABLE_OWNER_TRIGGER(delete_statement_trigger)
