/**
 * @file token_typanalyze.c
 * @brief Analyze function of the @c random_variable and @c agg_token types.
 *
 * Both types have a btree operator class, so that some queries parse or can
 * be sorted, but the order of their values means nothing for the planner, and
 * comparing two of them raises an error (@c random_variable) or a warning
 * (@c agg_token).  The default analysis of a type with such a class sorts the
 * values.  Here, @c ANALYZE collects what it does for a type without any
 * comparison, such as @c json: the fraction of @c NULL values and the width.
 */
#include "postgres.h"
#include "fmgr.h"
#include "commands/vacuum.h"

/**
 * @brief Compute the statistics of a column of tokens.
 *
 * Same results as the @c compute_trivial_stats function of PostgreSQL, which
 * is not exported, for a type of fixed length.
 *
 * @param stats      Statistics to fill in.
 * @param fetchfunc  Function that gives the value of a row of the sample.
 * @param samplerows Number of rows in the sample.
 * @param totalrows  Estimated number of rows in the table (unused).
 */
static void
compute_token_stats(VacAttrStatsP stats, AnalyzeAttrFetchFunc fetchfunc,
                    int samplerows, double totalrows)
{
  int null_cnt = 0;

  for(int i = 0; i < samplerows; ++i) {
    bool isnull;
    (void) fetchfunc(stats, i, &isnull);
    if(isnull)
      ++null_cnt;
  }

  if(samplerows > 0) {
    stats->stats_valid = true;
    stats->stanullfrac = (double) null_cnt / samplerows;
    stats->stawidth = stats->attrtype->typlen;
    stats->stadistinct = 0.0; /* unknown */
  }
}

PG_FUNCTION_INFO_V1(token_typanalyze);
/**
 * @brief Analyze function of the @c random_variable and @c agg_token types.
 */
Datum
token_typanalyze(PG_FUNCTION_ARGS)
{
  VacAttrStats *stats = (VacAttrStats *) PG_GETARG_POINTER(0);

  stats->compute_stats = compute_token_stats;
  /* Same sample size as for the other types with the default target */
  stats->minrows = 300 * default_statistics_target;

  PG_RETURN_BOOL(true);
}
