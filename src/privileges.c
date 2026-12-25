/**
 * @file privileges.c
 * @brief Running SQL with the rights of another role, for ordinary users.
 *
 * ProvSQL keeps metadata in tables of its own schema, which ordinary users
 * cannot write, and maintains provenance mappings, which are tables of the
 * users.  Neither must be done by a @c SECURITY @c DEFINER function in SQL
 * that touches the tables of users: the triggers these define would run with
 * the rights of the owner of the extension, a superuser.  Hence two rules,
 * which this file implements:
 *
 * - the metadata is written by fixed statements, run as the owner of the
 *   extension (@c provsql_run_as_owner), once the function that asks for it
 *   has checked the rights of its caller (@c provsql_check_owner);
 * - a mapping is extended with the rights of the owner of the mapping.
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "catalog/namespace.h"
#include "catalog/pg_class.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_type.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"

#include "provsql_utils.h"
#include "privileges.h"

/**
 * @brief Run @p sql through SPI as @p userid, under @p search_path.
 *
 * On error, PostgreSQL restores the user and the settings along with the
 * (sub)transaction.
 *
 * @return The SPI result code, always that of a success.
 */
static int run_as(Oid userid, const char *search_path, const char *sql,
                  int nargs, Oid *argtypes, Datum *values, const char *nulls)
{
  Oid save_userid;
  int save_sec_context;
  int save_nestlevel;
  int rc;

  GetUserIdAndSecContext(&save_userid, &save_sec_context);
  SetUserIdAndSecContext(userid,
                         save_sec_context | SECURITY_LOCAL_USERID_CHANGE);
  save_nestlevel = NewGUCNestLevel();
  (void) set_config_option("search_path", search_path, PGC_USERSET,
                           PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);

  if(SPI_connect() != SPI_OK_CONNECT)
    provsql_error("Cannot connect to SPI");
  rc = SPI_execute_with_args(sql, nargs, argtypes, values, nulls, false, 0);
  if(rc < 0)
    provsql_error("Cannot execute '%s' (SPI code %d)", sql, rc);
  SPI_finish();

  AtEOXact_GUC(true, save_nestlevel);
  SetUserIdAndSecContext(save_userid, save_sec_context);
  return rc;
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

  run_as(owner, "pg_catalog, pg_temp", sql, nargs, argtypes, values, NULL);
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
 * @brief Run an @c INSERT into mapping @p mapping as its owner.
 *
 * @p format has a @c %s for each occurrence of the name of the mapping, at
 * most two.  Only the owner of the extension, which @c provenance_guard runs
 * as, may do so: a user has no business extending a mapping by hand but with
 * their own rights.
 */
static void insert_into_mapping(Oid mapping, const char *format,
                                int nargs, Oid *argtypes, Datum *values,
                                const char *nulls)
{
  HeapTuple tup;
  Oid       owner;
  char     *name, *sql;

  if(!superuser())
    ereport(ERROR,
            (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
             errmsg("permission denied to extend a provenance mapping")));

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
         nulls);
}

PG_FUNCTION_INFO_V1(extend_mapping);
/** @brief Add the (value, token) of a new row to a maintained mapping. */
Datum extend_mapping(PG_FUNCTION_ARGS)
{
  Oid   argtypes[2] = { get_fn_expr_argtype(fcinfo->flinfo, 1), UUIDOID };
  Datum values[2] = { (Datum) 0, (Datum) 0 };
  char  nulls[2] = { ' ', ' ' };

  if(PG_ARGISNULL(0) || PG_ARGISNULL(2))
    provsql_error("Invalid NULL value passed to extend_mapping");
  if(PG_ARGISNULL(1))
    nulls[0] = 'n';
  else
    values[0] = PG_GETARG_DATUM(1);
  values[1] = PG_GETARG_DATUM(2);

  insert_into_mapping(PG_GETARG_OID(0),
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

  values[0] = PG_GETARG_DATUM(1);
  values[1] = PG_GETARG_DATUM(2);
  insert_into_mapping(PG_GETARG_OID(0),
                      "INSERT INTO %s(value, provenance) "
                      "SELECT value, $2 FROM %s WHERE provenance = $1",
                      2, argtypes, values, NULL);
  PG_RETURN_VOID();
}
