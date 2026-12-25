/**
 * @file privileges.h
 * @brief Writing ProvSQL's own tables on behalf of ordinary users.
 */
#ifndef PRIVILEGES_H
#define PRIVILEGES_H

#include "postgres.h"

/**
 * @brief Run a fixed statement on ProvSQL's own tables, as their owner.
 *
 * The caller must have checked that the current user may ask for it.
 *
 * @param sql       Statement, which must qualify the names it uses.  It must
 *                  not fire anything a user defined.
 * @param nargs     Number of parameters.
 * @param argtypes  Their types.
 * @param values    Their values, none of which is NULL.
 */
void provsql_run_as_owner(const char *sql, int nargs, Oid *argtypes,
                          Datum *values);

/**
 * @brief Raise an error unless the current user owns relation @p relid.
 *
 * @param relid       The relation.
 * @param missing_ok  Whether a relation that does not exist is accepted.  A
 *                    superuser may always refer to one.
 */
void provsql_check_owner(Oid relid, bool missing_ok);

#endif /* PRIVILEGES_H */
