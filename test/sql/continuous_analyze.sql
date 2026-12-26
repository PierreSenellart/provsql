\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- ANALYZE of a table with a random_variable or an agg_token column: their
-- values are not to be sorted, so only the fraction of NULLs is collected.

CREATE TABLE rv_analyze AS
  SELECT i AS id, i % 5 AS grp,
         CASE WHEN i % 4 > 0 THEN normal(i, 1) END AS x
  FROM generate_series(1, 100) i;

ANALYZE rv_analyze;

SELECT attname, null_frac, avg_width, n_distinct,
       histogram_bounds IS NOT NULL AS histogram
FROM pg_stats
WHERE schemaname = 'provsql_test' AND tablename = 'rv_analyze'
ORDER BY attname;

-- Sorting remains an error
\set VERBOSITY terse
SELECT id FROM rv_analyze ORDER BY x;

DROP TABLE rv_analyze;

-- No warning on the order of aggregates
CREATE TABLE agg_analyze_base AS
  SELECT i AS id, i % 20 AS grp FROM generate_series(1, 100) i;
SELECT add_provenance('agg_analyze_base');
CREATE TABLE agg_analyze AS
  SELECT grp, sum(id) AS s FROM agg_analyze_base GROUP BY grp;

ANALYZE agg_analyze;

SELECT attname, null_frac, avg_width, n_distinct,
       histogram_bounds IS NOT NULL AS histogram
FROM pg_stats
WHERE schemaname = 'provsql_test' AND tablename = 'agg_analyze'
  AND attname <> 'provsql'
ORDER BY attname;

DROP TABLE agg_analyze;
DROP TABLE agg_analyze_base;
