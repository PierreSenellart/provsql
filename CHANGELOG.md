# Changelog

All notable changes to [ProvSQL](https://provsql.org/) are documented
in this file.  It mirrors the release-notes section of the website
([provsql.org/releases](https://provsql.org/releases/)) and is kept in
sync by the `release.sh` release-automation script.

## [1.14.1] - 2026-12-03

ProvSQL 1.14.1 makes `add_provenance` faster, corrects conditions on
aggregates that read no value from some rows, fixes the `d-tree`
probability method, and supports PostgreSQL 19.

#### Faster `add_provenance`

- `add_provenance` now fills the new column while rewriting the table,
  instead of updating every row, and computes statistics on it. The table
  is left without dead rows, and its own `UPDATE` triggers no longer fire.
  A `REPEATABLE READ` transaction opened before the call may see the table
  as empty. Contributed by @SoTrx (#113).
- Random UUIDs now come from the built-in `gen_random_uuid()` on
  PostgreSQL 13 and later, instead of `uuid-ossp`. Together, the two
  changes make `add_provenance` about 3 times as fast on a table of
  500,000 rows with two indexes.

#### Conditions on aggregates

- Rows whose argument is `NULL`, or that a `FILTER` leaves out, are now
  kept as members of their group, so that a condition on the aggregate
  (`HAVING`) takes their presence into account.
- `IS NULL` and `IS NOT NULL` on an aggregate are evaluated as conditions
  on the number of rows that have a value.
- An `OR` between such a condition and an ordinary one that holds is now
  correct in semirings that are not Boolean algebras.

#### Other changes

- `provenance()` over untracked data returns the semiring one.
- `d-tree` no longer takes exponential time on circuits with sharing, can
  be interrupted, accepts a relative accuracy (`kind=relative`), and
  rejects arguments it does not read.
- An error caught in a subtransaction nested more than 64 levels deep no
  longer silences later warnings.
- PostgreSQL 19 is supported.

## [1.14.0] - 2026-11-17

ProvSQL 1.14.0 computes exact probabilities faster. When a lineage
splits into parts that share no input tuple, each part is now evaluated
separately. And the d-DNNFs compiled in a session are kept: a later
lineage with the same structure, over other tuples or with other
probabilities, reuses them instead of being compiled again. Both are on
by default, with no change to queries. The choice of a probability
method is also more robust: a method that takes longer than expected is
retried later with a larger budget instead of being abandoned, and an
external compiler that runs far too long is stopped. The splitting and
the cache were contributed by Aryak Sen (#111).

###### Splitting independent parts

- When a lineage is an AND or an OR of parts that share no input
  tuple, the parts are grouped by the tuples they share and each group is
  evaluated separately. The probability of an AND is then the product of
  those of its groups, and that of an OR is one minus the product of
  their complements. A group with a single part is split again. A query
  whose answer combines many unrelated groups, such as the lines of each
  order, is then as fast to evaluate as its hardest group.
- With the default method, splitting is tried when `independent` fails,
  and a method is chosen for each group. The new setting
  **`provsql.idp_fold`** (default `auto`) can turn it `off`, or `on` for
  a method called by name, which then runs on each group.
- `provsql.last_eval_method` and Studio report such an evaluation as
  `fold`, followed by the methods used on the groups.

###### Reusing compiled d-DNNFs

- Each session keeps the d-DNNFs built by `tree-decomposition` and
  `compilation`, indexed by a canonical form of the circuit, which
  records its structure but not its input tuples. A circuit is looked up
  piece by piece (first its independent parts, then the rest), and only
  the pieces not found are compiled. The answers of a single query often
  have the same structure, so most of them need no compilation.
- The new setting **`provsql.prob_cache`** (default `auto`, which uses
  the cache with the default method only) can turn it `off`, or `on` for
  `tree-decomposition` and `compilation` called by name; each of these
  then only reuses d-DNNFs it compiled itself.
- **`provsql.prob_cache_size`** (default 64 MB) limits the cache of each
  session. The least recently used d-DNNFs are removed first, and a
  d-DNNF larger than a quarter of the limit is not kept. When
  `provsql.max_memory` is set, the cache uses at most a quarter of it.
- `provsql.last_eval_method` reports a result taken from the cache as
  `cache:<method>`.
- Four functions, meant for tests and debugging, show how the cache
  works: `circuit_canonical_form` and `circuit_island_key` return the
  keys of a circuit, and `prob_cache_stats` and `prob_cache_reset` show
  and empty the cache of the session.

###### Choosing a probability method

- **A method that exceeds its budget is retried.** When tree
  decomposition or the d-tree takes more than the budget it was given, it
  is put back in the list of methods with a higher cost and may be tried
  again with a larger budget. The time wasted on it is thus at most a
  constant multiple of the time it finally takes. When a circuit is
  evaluated in parts, the parts share one budget.
- **An external compiler that runs too long is stopped.** A
  command-line compiler chosen automatically is stopped after ten times
  the expected cost of the next-best method, and put back in the list
  with that cost. A compiler called by name, or the last method left,
  still runs until `statement_timeout`. Compilers reached through KCMCP
  are not stopped this way.
- When tree decomposition fails on one part of a circuit, it is tried
  on the whole circuit, where it may succeed.
- An error about a missing external compiler is no longer hidden when
  the method was retried.

###### Upgrading

`ALTER EXTENSION provsql UPDATE` from 1.13.1 only creates the four
debugging functions `circuit_canonical_form`, `circuit_island_key`,
`prob_cache_stats`, and `prob_cache_reset`. No gate type, type,
operator, cast, or aggregate changes, and the circuit store format is
unchanged. New configuration parameters: `provsql.idp_fold`,
`provsql.prob_cache`, `provsql.prob_cache_size`. With the default
method, `provsql.last_eval_method` may now report `fold` or `cache:…`;
the probabilities themselves are unchanged.

ProvSQL Studio 1.9.1 is released alongside.

## [1.13.1] - 2026-11-01

ProvSQL 1.13.1 is a bug-fix release for **bounded and interruptible
evaluation**. A provenance circuit loaded for evaluation could exceed
`provsql.max_memory` before the limit was checked, a signal arriving
during an exchange with the circuit-store worker could leave a backend
waiting forever, and a cancel or `statement_timeout` did not reach a
backend waiting on that worker. All three are fixed, circuits load
faster and in less memory, and a new function, `sr_formula_rows`, gives
the formula of a token whose `sr_formula` is too large to be produced
as a single string. It also fixes two outer-join and `HAVING` shapes
that were rejected.

###### Memory limit and cancellation

- **`provsql.max_memory` is enforced while the circuit is read.** The
  store worker checked the budget once per gate, so a single gate with
  a very large number of wires (an aggregate over millions of rows, for
  instance) could be read in full before the check. It now checks per
  wire, and hashes gate names incrementally instead of building the
  whole name of a large gate first. The query fails with SQLSTATE
  `54000` instead of the backend being killed by the operating system.
- **A signal no longer breaks an exchange with the store worker.** A
  read or write on the pipe between a backend and the worker that was
  interrupted by a signal was not retried: a circuit could be sent only
  in part, leaving the backend waiting for an answer that would never
  come, or a message could be left half-read. Both directions now retry
  until the message is complete.
- **Cancel and `statement_timeout` stop a backend waiting on the
  store.** A backend waiting for the worker's answer, or for the lock
  that serializes access to it, now notices a cancel request or a
  statement timeout and raises the usual error.

###### Faster circuit loading

- Circuits are loaded with a heap-based work list, one store lookup per
  gate and one hash per wire, and gate UUIDs are kept as 16 bytes
  instead of strings, which lowers both the time and the memory of
  every evaluation over a large circuit.

###### `sr_formula_rows`

- **`sr_formula_rows(token, mapping, max_size)`** returns the formula of
  `sr_formula` as a set of `(name, formula)` rows of bounded size. Row
  `#1` is the formula of the token; a sub-formula of more than
  `max_size` symbols (50 by default) is named `#2`, `#3`… and given a
  row of its own, and a sum or product with many terms is written with
  an ellipsis and its number of terms, its terms becoming rows
  `#k.1`, `#k.2`… Rows are produced one at a time, each reading only
  the part of the circuit it needs, so `LIMIT`, a cursor, or paging
  bound the work. Like `sr_formula`, it accepts any token type, so the
  aggregate of a subquery can be passed directly.

###### Query rewriting

- **Outer joins over an input that holds an outer join.** When the
  input of an outer join contains an outer join itself, and an
  aggregate over it, the arms of the lowering read it from a shared
  CTE; a comparison on that aggregate is now recognized there, and an
  unmatched row yields one null-padded row, not one per value the
  aggregate takes.
- **A join beside an outer join that reads a `WITH` entry** of the
  statement is now rewritten correctly when it is moved into a
  subquery.
- **`HAVING` added to any condition.** When the rewriting adds a
  condition to an existing `HAVING`, it now wraps any Boolean condition
  (a function call, a `CASE`…), not only comparisons and Boolean
  operators.
- The set-operation column loop is bounded by an `AttrNumber`, and the
  safe-query column table is sized in `Size`.

###### Platforms

- Compiler and linker warnings of the macOS and PostgreSQL 18 builds
  are fixed. PostgreSQL 18 is now tested on arm64 Linux in CI, and the
  documentation lists the tested platforms (native Windows is not
  supported; WSL is).

###### Upgrading

`ALTER EXTENSION provsql UPDATE` from 1.13.0 only creates
`sr_formula_rows`. No gate type, type, operator, cast, or aggregate
changes, and the circuit store format is unchanged.

## [1.13.0] - 2026-10-17

ProvSQL 1.13.0 is a hardening and performance release. Over two months,
the rewriting was run against thousands of real-world SQL queries and
compared, possible world by possible world, with what PostgreSQL itself
answers. Every internal error and every wrong answer this turned up was
fixed, either by tracking the construct exactly or by refusing it with a
documented reason. Tracking provenance became much cheaper, long
evaluations can now be bounded and cancelled, and the circuit store became
transactional. Along the way, the rewriting learned a large part of the
SQL that real queries use and that it used to refuse or read only on the
actual data: window functions and ranking, `ORDER BY … LIMIT`,
`INTERSECT`, `DISTINCT ON`, grouping sets, materialized views, and
recursion over cyclic data in every semiring, with probabilities sampled
on large graphs. Two new kinds of semirings are added and shown to work
in case studies: non-commutative semirings, for the best paths in a
graph while evaluating a recursive query over it, and Boolean algebras
of sets, for the clearance levels at which a row is visible or the
purposes it may serve.

#### Faster provenance tracking

- **Gate creation moved to C.** The gate builders (`times`, `plus`,
  `monus`, `delta`, semimodule, aggregate, and comparison gates) are
  written in C instead of SQL, create a gate together with its
  annotations in a single message to the circuit store, and no longer
  wait for an answer; the store worker buffers its reads. This cuts the
  cost of tracking provenance substantially.
- **The backend's gate cache** is sized by the new
  `provsql.gate_cache_size` (64 MB by default), and the evaluation of
  comparisons reads the gates it needs through it.
- **Closed forms for `HAVING`.** Comparisons of `MIN` / `MAX` with a
  constant are evaluated in a single scan of the group, in every
  semiring where this is exact. Two comparisons of one `COUNT` (a range
  such as `count(*) BETWEEN 3 AND 5`) are resolved as a Poisson-binomial
  range. Several conditions on the aggregates of one group are resolved
  together, in one enumeration of the group's worlds, rather than as the
  product of their separate provenances.
- **Moments of aggregates** are computed exactly over the possible worlds
  of up to 20 inputs before falling back to sampling; the variance of a
  `SUM` or a `COUNT` over independent rows is computed directly from the
  probability of each row, at any size.
- **Hashable joins.** The `IS NOT DISTINCT FROM` join conditions the
  rewriting builds become a plain `=` where one side cannot be `NULL`.
- **Semiring evaluations run in parallel workers**: `sr_*` functions in a
  query PostgreSQL parallelizes are evaluated by its workers.
- **Choosing a probability method** costs less on large circuits: the
  treewidth is first bounded in linear time, and the tree decomposition
  is attempted only within a budget.

#### Bounded and interruptible evaluations

- `statement_timeout`, a query cancel, and `pg_terminate_backend` now stop
  ProvSQL's long evaluations (possible-world enumerations, sampling,
  moments, Shapley values, semiring evaluation) instead of waiting for
  them to finish (#102).
- **`provsql.max_memory`** sets a per-statement memory budget for
  evaluations, external tools and their children included;
  **`provsql.max_worlds`** stops a condition on an aggregate whose group
  has more possible worlds than allowed. Both are raised as
  `program_limit_exceeded`, with a tag and a hint (#103).
- `provsql.max_memory` also covers loading the circuit, in the backend
  and in the background worker that builds it from the store, which
  refuses a circuit larger than what remains of the statement's budget
  and gives the memory of a large circuit back once it has sent it
  (#104). A text result over 1 GB, the most PostgreSQL holds in one value, stops
  with the same kind of error, `result-too-large`, whatever the setting;
  a formula that writes out a shared sub-circuit at each of its uses can
  reach that size.
- A rewriting that would outgrow memory (a long chain of outer joins) is
  refused.

#### Refusals and warnings with a reason

- **Tagged refusals.** A query ProvSQL cannot track is refused with
  `SQLSTATE 0A000` (feature not supported) instead of an internal error,
  and every refusal names its cause on its `DETAIL` line,
  `provsql-reason: <tag>; scope: <scope>`. The scope says whether the
  refusal is **deliberate** (the shape has no provenance to give, such as
  `EXCEPT ALL`), a **gap** (provenance exists and is not computed yet),
  or **out of scope**. Most refusals carry a `HINT` saying how to write
  the query instead.
- **Untracked parts are reported.** Where a part of a query is evaluated
  as plain SQL (an aggregate read as a plain value, a subquery in a block
  left untracked, an `ORDER BY … LIMIT` read as a truncation), a tagged
  `WARNING` is raised. Setting `provsql.implicit_freeze = 'error'` turns
  these into refusals.
- **Undetermined orders are reported.** Where a result depends on an order
  the query does not determine, a `WARNING` is raised: `array_agg`,
  `string_agg`, the `json_agg` family, and `xmlagg` without `ORDER BY` or
  with ties; `lag`, `lead`, `first_value`, `last_value`, and `nth_value`
  over tying rows; an `ORDER BY … LIMIT` cutting through a tie. Ties are
  looked for among the rows of every world, those absent from the actual
  data included.
- **`plain()`** marks what should be read as plain SQL on purpose and
  silences the warning: `plain(expr)` for a value, `LIMIT plain(k)` for
  a truncation of the actual result, `FROM plain(NULL::t)` for a table.

#### Wider SQL coverage

- **Window functions:** `rank()`, `dense_rank()`, `row_number()`,
  `ntile()`, `percent_rank()`, `cume_dist()`, and aggregates over a
  frame determined by values, are tracked in every possible world.
  Other window functions still run, with a warning, and their results
  are read as plain values.
- **`ORDER BY … LIMIT` / `FETCH` / `OFFSET`** is read in every possible
  world as a selection on rank: a row is among the first `k` in the
  worlds where it is. `DISTINCT ON` is read as a `LIMIT 1` per group.
- **Set operations and grouping:** `INTERSECT`, `DISTINCT ON`,
  `GROUPING SETS` / `ROLLUP` / `CUBE`, and set operations nested in set
  operations.
- **Materialized views** over tracked relations keep the provenance of
  their rows, recomputed by `REFRESH MATERIALIZED VIEW`.
- **Outer joins:** chains of outer joins are tracked, and so are outer
  joins of an untracked table with a tracked one, the rows of the
  untracked table being certain.
- **Aggregates:** grouping by, or deduplicating on, an aggregate value
  (each row exploded into one row per value it can take); aggregates of
  aggregate results (`avg` of a `count`, `max` of a `sum`); `ln`, `exp`,
  `sqrt`, `power`, `round`, `floor`, `ceil`, `abs` of an aggregate
  result; `stddev` and `variance`; floating-point arithmetic over
  aggregates and differences of dates; `COALESCE`, `NULLIF`, `GREATEST`,
  `LEAST`, and `CASE` over aggregates. A comparison over an aggregate
  value in the select list, or a `COALESCE(aggregate, constant)`, is
  exploded into one row per value it takes, as is a `sum`, `min`, or
  `max` of aggregate results.
- **Subqueries:** scalar subqueries of more shapes are decorrelated (an
  expression over an aggregate, `ORDER BY … LIMIT 1`, under
  `COALESCE`), a nested
  `NOT EXISTS` is read as the antijoin or the division it expresses,
  and subquery conditions whose body groups rows are tracked.
- **Recursion over cyclic data, in every semiring.** A recursive CTE
  using `UNION` is recorded as a system of equations between its rows,
  which each semiring solves according to its properties at evaluation
  time: by Dijkstra's algorithm or value iteration in absorptive
  semirings, by Kleene star in those that have one, and with a tagged
  refusal where no method applies. Acyclic parts stay ordinary
  circuits; `sr_formula` prints a cyclic part as its equations, and
  PROV-XML, where-provenance, and ProvSQL Studio read them too. A
  recursion using `UNION ALL` is the bag recursion SQL defines, one row
  per derivation. The `SEARCH` and `CYCLE` clauses are refused with a
  tag; a path built as an array of the column's own type is tracked.
- **Probabilities of recursive queries on cyclic data.** An exact
  probability expands the equations into a Boolean circuit, which is
  refused where it would be too large (a city's transport network). The
  sampling methods (`'monte-carlo'`, `'stopping-rule'`, and the
  `'additive'` and `'relative'` guarantees) then solve the equations in
  each sampled world instead, at a cost of the order of the query's
  provenance, exploring the recursion only as far as the requested row
  needs.

#### New semirings

- **Paths in a graph.** A product of
  provenance now keeps the order of the query (for a join, the order of
  the `FROM` clause), and three new semirings with a non-commutative
  multiplication read that order. `sr_regex` gives the derivations of a
  row as a regular expression over the labels of its input tuples, with
  a Kleene star for a recursion on cyclic data. `sr_tropical_paths` gives the least
  cost of a derivation together with all the derivations of that cost,
  as a regular expression; `sr_best_path` gives the least cost with one
  derivation of that cost, the one with the fewest labels, as an array of
  labels: on a path query, a shortest path, step by step. `sr_regex` and
  `sr_tropical_paths` need the recursive relation at the same place of
  every recursive `FROM` clause and do not support difference (outer
  joins, `EXCEPT`); `sr_best_path` has neither restriction. All three
  refuse `HAVING`. Case study 3 now uses them to follow journeys, with
  changes, over the whole Île-de-France network.
- **Subset, clearance, and consent.** `sr_subset` evaluates provenance
  over the sets of labels of a user enum, with negation (`EXCEPT`,
  `NOT EXISTS`) read exactly. `sr_clearance` returns the clearance
  levels at which a user sees a row (with negation, a set that need not
  be upward-closed; `visible_at` and `clearance_settling` read it);
  `sr_consent`
  returns the purposes an answer may serve given the purposes each
  input tuple is consented for (`consented_for`, `consent_purposes`,
  `consent_conflicts`). Case study 1 and the new case study 9 (a
  sales-forecast dashboard) use them.

#### Provenance mappings

- **Labels of multivalued inputs.** A provenance mapping can label the
  values of a multivalued input (one choice of a `repair_key` block), and
  `sr_formula`, `sr_boolexpr`, `view_circuit`, and PROV-XML show them.
  Case study 5 uses them.

#### Persistence

- The circuit store is **transactional**: the gates a rolled-back
  transaction created are left as harmless orphans, and a probability it
  wrote is cleared.
- Per-relation metadata moved from an mmap file to a heap table,
  `provsql.table_info`, so it follows transactions and `pg_dump`. The
  upgrade migrates it.
- A WAL resource manager lets **streaming replication** carry the
  circuit store to a standby (PostgreSQL 15 and later;
  `provsql.store_wal_logging`, which requires
  `provsql.store_synchronous_commit`).
- Store records replayed from the WAL before ProvSQL's worker has started
  (at crash recovery, or when a standby starts) are kept and applied
  once it runs.
- `check_store()` reports inconsistencies in a database's store, and
  `circuit_cleanup()` rebuilds it keeping only what stored tokens reach.
- A new chapter, *Persistence, backups and replication*, explains what
  survives a crash, how to back up the store alongside `pg_dump`, and
  how to replicate it.

#### Diagnostics

- `provsql.build_id()` reports the commit the loaded library was built
  from.
- `provsql.verify_rewrite` checks the query after each rewriting pass,
  and `provsql.trace_rewrite` reports which passes changed it. The
  regression suite runs with `verify_rewrite` on in CI.
- ProvSQL loads in PostgreSQL builds with assertions enabled.

#### Fixes

Among the many fixes, the ones most likely to have affected results:

- **Memory corruption in rewritten outer joins and `EXCEPT`.** The join
  entries the rewriting builds had column lists PostgreSQL does not
  expect, which could corrupt memory and crash the server, depending on
  the heap layout.
- **Long aggregate values.** An aggregate whose value takes more than
  about 4 KB as text (an `array_agg` or a `string_agg` over a large
  group) crashed the backend; it is now recorded whatever its length.
- **Division by zero.** In a tracked query, a division by zero in a
  world where the divisor is zero gives `NULL` there instead of raising
  for the whole query, and rows whose condition holds in no world are
  dropped.
- **Set operations** whose arms name the `provsql` column differently
  no longer misalign their columns.
- **`EXCEPT ALL`** over tracked relations, whose rows are not those of
  the algebra's difference, is refused instead of answered wrongly; an
  untracked `EXCEPT` arm now removes rows.
- **`FILTER`** on aggregates is honoured in the circuit, and `NULL`
  inputs of `array_agg`-like aggregates are kept.
- **Whole-row values** of tracked relations no longer include the
  provenance token, so equal rows compare and group as equal; a
  `NATURAL` join or `USING` no longer joins on `provsql`.
- **Values defined in no world.** `expected`, `variance`, quantiles,
  covariance, and entropy return `NULL` for a value that exists in no
  world (an aggregate over a group that is empty in every world, a
  division by a constant zero), where some of them returned NaN or an
  infinity. The
  support and bounds of a `SUM` or a grouped `COUNT` are taken over the
  worlds where it has a value. A NaN stored in the data now
  propagates as it does in PostgreSQL instead of being skipped, a
  `NULL` value in an aggregated row is skipped instead of making the
  result NaN, and comparisons, `MIN` / `MAX`, and percentiles order NaN
  as PostgreSQL does.
- **Aggregate results stored by `INSERT … SELECT`** are stored as the
  type of their column: an `array_agg` stored in an `integer[]` column used to hold the
  bytes of a provenance token, and crashed the server when read.
- **Recursive queries:** the other CTEs of a `WITH RECURSIVE` are
  available in the body of the recursion.
- **`AGG(DISTINCT …)` of a scalar aggregation with `HAVING`** reads its
  own row instead of an empty one.
- **Views defined before their tables were tracked** carry provenance;
  a query over one used to be answered without it, and without a
  warning.
- **An uncorrelated `EXISTS` or `NOT EXISTS` over a `WITH` entry or a
  derived table** is tracked, as it was over a table; it used to be
  refused, or, over a `WITH` entry, to fail with an internal error.
- **`GROUP BY ()`** and a `HAVING` with neither an aggregate nor a
  `GROUP BY` are the aggregation without `GROUP BY`: one row in every
  world, even over no input row,
  annotated 𝟙. `GROUP BY ()` used to give the row the provenance of a
  group, absent where the input is empty, and `SELECT 'c' FROM t HAVING
  true` over a tracked table crashed the backend. To collapse an event
  into one token, group on a column the `WHERE` fixes, or use
  `SELECT DISTINCT`, as case study 8 and the conditioning chapter now do.
- **`choose()` warns where its order is not determined**, as `array_agg`
  does: ties on its `ORDER BY`, or no `ORDER BY`, with different values
  in some world. This covers a scalar subquery or `LATERAL` join with
  `ORDER BY … LIMIT 1` on tied rows, which used to pick one silently.
- **`max(d) - min(d)` over dates** is tracked, as a difference of two
  integers of days; it used to fail with a cast error (#106). The same
  difference read through a subquery, whose columns are aggregate
  results already, is computed on the values, with a warning.
- **A locking clause** (`FOR UPDATE`, `FOR SHARE`, `SKIP LOCKED`…) in a
  query over tracked relations is refused (`provsql-reason:
  locking-clause`); it used to be answered, and over an outer join to
  fail with an internal error. `FOR KEY SHARE`, which foreign-key
  checks take, is let through.
- **Sublinks in an outer join's `ON` condition** (`IN`, `NOT IN`,
  `EXISTS`, `NOT EXISTS`) are tracked; they used to make PostgreSQL's
  planner fail.
- **Where-provenance** merges the columns of a join only on its equality
  conditions, not on other comparisons.
- **`identify_token`** finds tables outside the `search_path` and
  returns them schema-qualified; it and `resolve_input` skip a table
  dropped or exclusively locked in the meantime instead of failing or
  waiting on it.
- **Dropped databases:** their circuit stores are closed by the worker,
  and an exception in the worker is reported as an error instead of
  stopping it.
- **Functions that sample are `VOLATILE`**, so that two calls in a query
  are two draws and none is evaluated once at planning time; those that
  cannot run in a parallel worker are `PARALLEL UNSAFE`.
- Dozens of internal errors on real-world query shapes now give an
  exact answer or a tagged refusal.

#### Upgrading from 1.12

Most queries that ran on 1.12 run unchanged. A few answer differently,
because 1.13 reads them in every possible world, as the semantics has
them, where 1.12 read them only on the actual data, the one world the
database stores:

- **`ORDER BY … LIMIT k`** (and `FETCH`, `OFFSET`)
  returns every row that is among the first `k` in some world, each
  annotated by that condition: possibly many more rows than `k`, and,
  over hundreds of candidates, a circuit that costs memory and time. To
  keep the reading of 1.12, the first `k` rows of the actual data,
  each with its own provenance, write `LIMIT plain(k)`, as the warning on
  such a query suggests.
- **Rows that are answers only in other worlds are returned** with
  their condition: the candidates of a `LIMIT`, as a selection on an
  aggregate value already did. To keep only the rows of the actual data, filter on
  `present(provenance())` in an enclosing query. A `LIMIT plain(k)`, or
  a `LIMIT` without `ORDER BY`, cuts the tracked result, such rows
  included: to cut only among the actual rows, filter on
  `present(provenance())` in the `WHERE` of the query the `LIMIT` cuts,
  not above it.
- **`GROUP BY ()`** is the aggregation without `GROUP BY`: its row is
  there in every world, annotated 𝟙. To collapse an event into one
  token, group on a column the `WHERE` fixes, or use `SELECT DISTINCT`.
- **More warnings**: parts of a query read as plain values, and orders
  the query does not determine (`choose()` included), are now reported;
  `plain()` marks what is meant, and `provsql.implicit_freeze = 'error'`
  turns the warnings into refusals.
- **Refusals that were answers or internal errors**: `EXCEPT ALL`,
  locking clauses (`FOR UPDATE`, `FOR SHARE`) over tracked relations,
  and an `INSERT … SELECT` of a `provsql` column into an untracked table
  (store `provenance()` instead).
- **Probabilities are written once** (see below): a script that calls
  `set_prob` again on the same rows needs `replace_input`.

#### Compatibility

- **PostgreSQL 10 is no longer supported.** ProvSQL 1.13.0 supports
  PostgreSQL 11 to 18, and has been tested on PostgreSQL 19 RC1.
- **`set_prob` is write-once.** Writing a probability on a gate that
  already has a different one is refused; to give a tuple a new
  probability, use `replace_input` (or `replace_block` for a
  `repair_key` block), which mints a fresh input gate.
  `probability_is_set` tells whether a probability was written.
- **`rv_sample`** returns `NULL` for a draw where the value does not
  exist, instead of NaN.
- **Removed functions:** `set_infos` and `set_extra` (a gate now records
  its annotations when it is created), `epsilon` (a probability
  threshold below which a value was read as undefined; a value is now
  undefined only where it exists in no world), and `eval_recursive`
  (replaced by the equation systems).
- **New configuration parameters:** `provsql.gate_cache_size`,
  `provsql.implicit_freeze`, `provsql.max_memory`, `provsql.max_worlds`,
  `provsql.store_synchronous_commit`, `provsql.store_wal_logging`,
  `provsql.trace_rewrite`, `provsql.verify_rewrite`.

ProvSQL Studio 1.9.0 is released alongside.

## [1.12.0] - 2026-08-07

ProvSQL 1.12.0 widens three surfaces that used to refuse work they were
within reach of, and makes the probability evaluator say which route
answered a query. The Möbius route now handles UCQs with **self-joins**;
the **formula** pseudo-semiring renders the whole circuit vocabulary,
including the measure carriers that have no leaf mapping at all; and the
random-variable and aggregate rewrites reach the value positions of
`INSERT` and `UPDATE`, where an expression that succeeded one
position over used to raise. The three planner-time routes – the
safe-query rewriter, the joint-width UCQ compiler and the
bounded-treewidth reachability compiler – stop collapsing into a generic
`independent` and report under their own names, which ProvSQL Studio
1.8.0 surfaces in its eval strip.

#### Möbius: self-joins

The Möbius route – exact linear-time probability for safe-by-cancellation
UCQs – now handles queries with **self-joins**, through variable ranking
and shattering of the repeated atom. Previously such a query fell back to
a general-purpose method. New regression coverage in `mobius_selfjoin`.

A Möbius root that is already a signed combination no longer gets a
redundant identity wrapper.

#### Evaluation routes report under their own names

The three planner-time routes – the safe-query (read-once) rewriter, the
joint-width UCQ compiler and the bounded-treewidth reachability compiler
– each replace a query's ordinary lineage with a circuit of their own and
hand it to the same dispatcher, which evaluated all three by the
independent sweep and reported them all as `independent`. Each route now
stamps a tag on the root it produces, so `provsql.last_eval_method`
reports `sq-rewrite`, `bounded-jw` or `reachability`, and each is
accepted as an explicit `probability_evaluate` method. ProvSQL Studio
1.8.0 surfaces them in the eval strip on exactly the circuits that carry
the tag.

#### The formula pseudo-semiring renders every gate type

`sr_formula` renders the whole circuit vocabulary – the measure carriers
(`gate_rv`, `gate_arith`, `gate_mixture`, `gate_case`), conditioned gates,
aggregates – instead of refusing the gates the evaluating semirings
cannot interpret. Its provenance mapping becomes **optional**
accordingly: a measure-carrier circuit has no input leaves to name, and an
unnamed leaf renders as an abbreviated UUID rather than collapsing to the
semiring's `𝟙`.

#### Fixes

- **`GREATEST` / `LEAST` over `random_variable` in `INSERT` / `UPDATE`.**
  The order-statistic lift now reaches the values a data-modifying
  statement supplies directly – single-row `INSERT ... VALUES`, multi-row
  `VALUES`, and `UPDATE ... SET` – so the expression behaves there as it
  does in a `SELECT` list instead of falling through to the
  meaningless-comparison error. `GREATEST` is SQL grammar rather than an
  overloadable function, so there was no way to reach the lifted form from
  those positions.
- **An aggregate over a tracked relation can be `INSERT`ed.**
  `INSERT INTO summary SELECT count(*) FROM tracked` used to fail with
  "table row type and query-specified row type do not match": the
  aggregate rewrite retypes the column to `agg_token` after parse analysis
  has already fixed the target row type. The retyped columns are now cast
  back to the declared type, storing the aggregate's value (with a warning
  that the aggregate's own provenance is dropped) and, on a tracked
  target, still filling the row's `provsql` column.
- **`remove_provenance` is idempotent**, matching `add_provenance` and
  `create_provenance_mapping` since 1.9.0: removing provenance from a
  table that never had it is a `NOTICE`-and-no-op rather than an error.
- `delta` is the support indicator in the why- and which-provenance
  semirings.
- The benchmark scripts are repaired and their reference route tables
  updated; a route benchmark is added for the bounded-treewidth
  reachability compiler.
- The Lean references in the documentation and website are resynced with
  the current formalization.

#### Upgrading

`sql/upgrades/provsql--1.11.1--1.12.0.sql` replaces three function bodies
(`assume_boolean`, `sr_formula`, `remove_provenance`); no gate type, type,
operator, cast or aggregate changes.

## [1.11.1] - 2026-08-04

ProvSQL 1.11.1 is a bug-fix release for **aggregate provenance**. It
corrects the annotation an aggregate comparison produces once the
comparison and the aggregation are not in the same query block – where a
join partner's annotation could be dropped, a second comparison could
erase the first, and, past one level of subquery nesting, the comparison
could be silently ignored altogether – and brings the empty-aggregate-group
convention in line with SQL. Two changes are visible to queries that ran
without error before; both are listed under *Behaviour changes* below.

##### Behaviour changes

- **An empty aggregate group is SQL `NULL`.** `provsql.sum`, `min`, `max`
  and `product` over a `random_variable` column returned an identity
  element for a group with no row – `as_random(0)`, `-inf` / `+inf`,
  `as_random(1)` – while standard SQL and ProvSQL's own `agg_token` path
  both report `NULL` there. They now agree; `avg` already did. The
  identity elements keep their real job, which is the value an absent row
  contributes *inside* the fold, and are unchanged in that role.
- **`count(*)` records `COUNT` on its aggregate gate.** It was rewritten
  to `SUM` over per-row 1s, leaving evaluators to guess the aggregate back
  from the values being all-one – which cannot tell `count(*)` from a sum
  over a column of ones, and loses the one thing that separates them over
  an empty set (a count is 0, a sum is `NULL`). The gate now carries the
  aggregate the query wrote. See *Upgrading* for the one consequence.

##### Aggregate comparisons

A comparison on an aggregate is lifted into the circuit as a `cmp` gate
whose possible-world enumeration already entails that the compared group
exists. It therefore supersedes that group's `δ` rather than multiplying
with it. What it supersedes is now determined structurally – the `δ` over
the compared group, and nothing else – rather than by dropping the whole
annotation the comparison arrived through.

- **A join partner's annotation survives.** `WHERE c >= 2` over a grouped
  subquery joined to another tracked relation kept only the comparison,
  dropping the partner's annotation from the circuit entirely. It is now
  retained, whether the join sits beside the aggregation or is bundled
  with it inside a view or CTE.
- **A comparison over a comparison keeps both.** A second aggregate
  comparison on the same group discarded the first, reporting
  `P(c <= 2)` where `P(c >= 2 ∧ c <= 2)` was meant.
- **Nesting depth no longer matters.** More than one subquery level
  between the aggregation and the comparison left the column at its
  pre-rewrite scalar type, so the comparison was executed on the raw
  composite datum: wrong rows, wrong annotation, no error. Every depth
  now produces the annotation the fused `HAVING` produces.
- **An aggregate-free disjunct keeps group existence.**
  `HAVING count(*) >= 4 OR g = 1` reported certainty for a group that is
  present only sometimes, because the ordinary condition's deterministic
  indicator says nothing about whether any row exists. The `δ` is now
  kept whenever some disjunct is aggregate-free.
- **`IS [NOT] NULL` on a subquery's aggregate.** Previously rejected one
  level down with *Unknown structure within Boolean expression*; it is
  evaluated in the block that owns the aggregate and matches the fused
  `HAVING agg IS NULL` exactly.

##### Empty groups in probability evaluation

- **An aggregate with no surviving contributor declines its world.** In
  the joint possible-world enumeration, `SUM` over a world where every
  contributed value was `NULL` – or where the group is absent – counted as
  0, so `HAVING sum(CASE WHEN … END) + count(*) >= 1` over-reported. The
  same reading fixes comparisons spanning two groups, where a world with
  one group empty was still counted.
- **A scalar aggregation's empty input is a real world.** With the
  aggregate under arithmetic, the enumeration skipped it unconditionally,
  so `HAVING count(*) + count(*) <= 0` reported 0 rather than the
  probability that the table is empty. The single row of a scalar
  aggregation exists over empty input, and is now enumerated.
- **Monte Carlo agrees with the exact evaluators** on an empty-group
  `SUM`, which it reported as 0 rather than `NULL`; an `(ε, δ)` request on
  a large-support aggregate could be off by the probability that the group
  is empty.

##### Semiring evaluation

- **One unresolvable comparison no longer costs the others.** The HAVING
  pre-pass abandoned every remaining comparison gate after the first it
  could not expand, so a gate it had handled perfectly well was demoted to
  an opaque `cmp` – visible in `sr_formula`, fatal in the semirings that
  reject one. Each gate is now resolved on its own.

##### Upgrading

`ALTER EXTENSION provsql UPDATE;` is enough. Sessions open across the
upgrade should reconnect: the extension caches function OIDs per session,
and the upgrade script resets that cache for the session that runs it
only.

Because `count(*)`'s gate now records `COUNT`, the same query mints a
different – content-addressed – token than it did in 1.11.0. Circuits are
unaffected and queries simply build the new gate. A token **already
materialised in a user table** still points at the old gate, which reads
as a plain `SUM`; for a *scalar* `count(*)` that means it keeps the
previous empty-input behaviour until the query is re-run. Grouped
aggregates are unaffected either way.

## [1.11.0] - 2026-07-17

ProvSQL 1.11.0 grows the random-variable surface into a small **Bayesian
inference engine**: a distribution's parameters can themselves be random
variables (compound / hierarchical models), and observing data conditions
those latent parameters into their posterior – in exact closed form for
the classic conjugate prior/likelihood pairs, by likelihood weighting
otherwise – all in SQL. It also extends the inversion-free exact-probability route to
set-semantics `UNION`, adds **maintained provenance mappings** that stay
correct under data modification (and therefore under temporal validity),
grows the distribution surface into a **suite of twelve continuous
families** (gamma / chi-squared, log-normal, beta, Weibull, Pareto,
inverse-gamma, inverse-Gaussian, logistic, alongside the discrete counts)
on a new per-family architecture, with quantile, information-theoretic
(entropy / KL / mutual information), covariance / correlation / stddev,
order-statistic, and nonlinear-transform readouts, brings **SQL-conformant
NULL semantics** to provenance over data with NULLs (`NOT IN`, `EXCEPT`,
NULL random variables), and decorrelates scalar sub-selects nested inside
target-list arithmetic.

#### Continuous distributions

- **Gamma family, general shape.** `provsql.gamma(k, lambda)` constructs a
  gamma-distributed `random_variable` for any real shape `k > 0`; its CDF
  (the regularised lower incomplete gamma) is evaluated in closed form by
  the analytic passes, moments are exact, and independent same-rate gammas
  sum to a gamma in the simplifier. `provsql.chi_squared(k)` is sugar for
  `gamma(k/2, 0.5)`. Integer shapes route through `erlang` (the gamma with
  integer shape), mirroring the `erlang(1, λ) → exponential` rule.
- **Log-normal family.** `provsql.lognormal(mu, sigma)` (exp of a
  `Normal(mu, sigma)`): closed-form moments, CDF, quantiles, and interval
  conditioning; products of independent lognormals fold to a lognormal;
  and the `exp(normal(...))` / `ln(lognormal(...))` bridges are exact in
  both the simplifier and the moment/quantile evaluators – log-scale
  models stay closed-form end to end.
- **Beta family.** `provsql.beta(alpha, beta)` on the unit interval
  (`Beta(1,1)` routes through `uniform`): closed-form moments, an
  incomplete-beta CDF, bisection quantiles, and closed-form truncated
  moments under interval conditioning.
- **Weibull and Pareto families.** `provsql.weibull(k, lambda)` (scale
  convention; `k = 1` routes through `exponential`) with exact
  quantiles, closed-form truncated moments, a same-shape comparator and
  min-stability; and `provsql.pareto(xm, alpha)` with divergent moments
  reported honestly as `Infinity`, exact truncated moments and
  conditional sampling by tail self-similarity, and an exact
  Pareto-vs-Pareto comparator for any parameters.
- **Inverse-gamma and inverse-Gaussian (Wald) families.**
  `provsql.inverse_gamma(alpha, beta)` (the reciprocal of a gamma, the
  conjugate prior for a Gaussian variance): a closed-form CDF via the
  regularised upper incomplete gamma, exact moments with divergent ones
  reported honestly as `Infinity`, and `β`-rescaling under positive
  scalings. `provsql.inverse_gaussian(mu, lambda)` (alias
  `provsql.wald`), the Brownian first-passage time: a closed-form CDF in
  the standard normal, finite moments of every order, `IG(cμ, cλ)`
  scaling, and a sum closure that folds independent inverse Gaussians
  sharing the ratio `λ/μ²` into one.
- **Logistic family.** `provsql.logistic(mu, s)`, the location-scale
  family whose CDF is the sigmoid: a threshold event over `Logistic(0, 1)`
  noise realises the **logit link** exactly (`P(eps < score) =
  sigma(score)`), the natural link for a log-odds / latent-utility
  selection model, where a Normal `eps` gives the probit (off by a ~1.6
  scale factor).
- **Discrete count distributions.** `provsql.poisson`, `binomial`,
  `geometric`, `hypergeometric` and `negative_binomial` constructors
  enumerate their pmf (in log space, stable at large parameters) into
  the existing categorical machinery – exact moments, quantiles, and
  point-mass `=`/`<>` probabilities, with "sampling without
  replacement" questions answered directly. The shared back end
  `categorical_from_log_pmf(outcomes, log_pmf)` is public, so any
  custom discrete pmf can be loaded from unnormalised log-masses.
- **Nonlinear transforms `^` / `pow` / `ln` / `exp` / `sqrt`.** The
  arithmetic surface on `random_variable` gains the power operator and
  the log/exp transforms (`sqrt` is sugar for `^ 0.5`), evaluated per
  Monte-Carlo draw with support intervals propagated soundly through
  them. Out-of-domain draws (`ln` of a negative, a negative base under a
  fractional exponent) raise actionable errors instead of being silently
  dropped; integer exponents are total. Enables generative constructions
  like `2 * u ^ 0.25` and log-scale modelling.
- **Quantile readout `provsql.quantile(x, p)`.** The inverse-CDF
  companion to `expected` / `variance` / `moment`: medians, percentiles,
  Value-at-Risk and credible intervals, with the same optional
  conditioning argument (`quantile(x | (x > 0), 0.5)` is the median of
  the truncated distribution, in closed form). Exact for bare random
  variables – each family's elementary inverse CDF, machine-precision
  Newton-polished for Normal, generic CDF bisection for Erlang / Gamma –
  and for categorical distributions; compound expressions fall back to
  the empirical Monte Carlo quantile.
- **Covariance / correlation / stddev readouts.** `provsql.covariance(x, y)`,
  `provsql.correlation(x, y)` and `provsql.stddev(x)` over
  `random_variable`, exact `0` covariance for structurally independent
  operands and correlation-aware when they share leaves, with the same
  optional `prov` conditioning argument as the moment dispatchers. When a
  shared-leaf pair has no closed form, both statistics come from a
  **single coupled Monte-Carlo pass** over the joint circuit – the sample
  covariance of paired `(x, y)` draws – so the estimator's noise scales
  with the covariance signal itself rather than with the product of the
  means (the naive `E[XY] − E[X]·E[Y]` subtraction across independent
  sampling runs), an order-of-magnitude tighter at the same
  `rv_mc_samples` budget.
- **`avg` over certain random variables is now exact.** On a
  provenance-tracked table with no `set_prob` (every tuple certainly
  present), `expected(avg(x))` and `variance(avg(x))` are computed
  analytically as `E[SUM] / n` rather than by Monte Carlo: a load-time
  peephole collapses a Bernoulli mixture whose selector is certainly
  true or false to its surviving arm, so `avg`'s provenance-weighted
  count reduces to the constant row count that the closed-form
  divide-by-constant evaluator consumes. A genuinely uncertain count (a
  tuple with a fractional probability) still couples numerator and
  denominator and is estimated by Monte Carlo, unchanged.
- **Family registry catalog `provsql.rv_families()`.** One row per
  registered continuous-distribution family: name token, parameter count,
  conventional parameter symbols, and a short display label. UI clients
  (ProvSQL Studio's circuit inspector) read it so families added to the
  extension render without a client upgrade.
- **Per-family distribution architecture.** The continuous families now
  live in `src/distributions/`, one self-registering implementation file
  per family behind an abstract `Distribution` interface with registries
  for the pairwise comparator and sum-closure rules. Adding a family no
  longer touches the evaluators; Gamma landed as the first family under
  the new layout without modifying any of them. Purely internal – no SQL
  or on-disk change from the refactor itself.
- **Comparisons, order statistics, and `CASE` over random variables.**
  The comparison operators `< <= = <> >= >` on `random_variable` columns
  are lifted by the planner hook into per-row `gate_cmp` provenance in
  `WHERE` / `JOIN` / target-list positions; `min` / `max` / `greatest` /
  `least` compute order statistics; and `CASE` over a random variable
  (abs / ReLU / clamp) – or over an aggregate carrier (`agg_token`
  branches) – lowers to a `gate_case` gate evaluated exactly. Two
  comparison events condition with `(A) | (B)`, lowered to
  `cond(A, B) = Pr(A ∧ B) / Pr(B)`, so correlated events reading the same
  leaf come out right.
- **RV comparisons in scalar and aggregate readouts.** A lifted
  comparison also surfaces as a Bernoulli event token in `expected(x <=
  c)`, inside aggregate readouts, and over pure-RV recursive CTEs, not
  only in `WHERE` / `HAVING`.
- **`probability` alias with a predicate overload.** `provsql.probability`
  is a short alias of `probability_evaluate` (same arguments, same C
  function), matching the concise `expected` / `variance` / `support`
  surface. Its `(boolean)` overload asks for the probability of an event
  in natural infix grammar – `probability(x > y)`,
  `probability((x >= 2000) | (x >= 1000))` – rewritten by the planner
  into the evaluation of the event's token; on a purely deterministic
  Boolean it is total (`1` when the event holds, `0` otherwise, NULL
  propagates), even with `provsql.active` off. The predicate overload
  deliberately lives only on the short name, so string-literal calls to
  `probability_evaluate` stay unambiguous.
- **Information-theoretic readouts.** `entropy(x [, prov])` (Shannon for a
  discrete root, differential for a continuous one, in nats), `kl(p, q)`
  (Kullback-Leibler divergence; `Infinity` when `p` is not absolutely
  continuous with respect to `q`), and `mutual_information(x, y)` (exact
  `0` for structurally independent pairs). Exact by quadrature / summation
  where the shape has a closed density, Monte Carlo histogram plug-in
  otherwise.
- **`percentile_cont` and the SQL-standard statistic aggregates.**
  `percentile_cont(f) WITHIN GROUP (ORDER BY rv)` and the ordered-set
  `covar_pop` / `covar_samp` / `corr` / `stddev_pop` / `stddev_samp` over
  `random_variable` (aggregate counterparts to the scalar `covariance` /
  `correlation` / `stddev` readouts), built from indicator-weighted power
  sums; only `percentile_cont` needed its own `gate_arith` opcode and MC
  sampler arm.
- **`gmm` and empirical loaders.** `provsql.gmm(weights, means, stddevs)`
  constructs a Gaussian mixture; `empirical_samples(samples)` loads an
  empirical distribution (the ecdf as a categorical: exact sample moments,
  analytic comparisons, exact quantiles) and `empirical_cdf(grid, cdf)` a
  piecewise-linear CDF table (a mixture of uniforms plus an optional
  atom). The shared back end `categorical_from_log_pmf(outcomes, log_pmf)`
  is public, so any custom discrete pmf loads from unnormalised
  log-masses.
- **Faster correlated-count readouts.** `expected` and `variance` over a
  correlated count sharing a latent now compute both moments in a single
  circuit load and hoist the latent-invariant work out of the quadrature
  grid.

#### Latent variables and Bayesian posterior inference

- **RV-valued distribution parameters (compound / hierarchical models).**
  A distribution constructor now accepts a `random_variable` (or an
  `agg_token`, or a `gate_arith` composition of them) where it used to
  require a concrete `double`: `provsql.normal(M, 1)` with
  `M ~ normal(0, 10)` is a Normal whose mean is itself random, i.e. a
  compound distribution. Every family gained the token-accepting
  constructor overloads, and the moment evaluator recurses into the
  parameter wires; for a family whose mean is affine in its parameters
  (Normal, Uniform, inverse-Gaussian, Logistic, Poisson)
  `E[X] = mean(E[θ])` stays **exact** with no Monte Carlo.
- **Observing data conditions a latent into its posterior.**
  `provsql.observe(x, datum)` binds an observed value to a
  random-variable leaf – equivalently `given(Y = d)` (or the prefix
  `| (Y = d)`), the predicate spelling the planner turns into the same
  observation evidence; `and_agg(...)` conjoins one observation per row
  into a single evidence circuit (the idiomatic
  `and_agg(| (Y = d))`); passing that circuit as the `prov`
  argument of `expected` / `variance` / `quantile` / `rv_sample` reports
  the **posterior** quantity, computed by likelihood weighting (each
  observation's density is its importance weight). `evidence(e)` returns
  the marginal likelihood `P(data)`. The one new gate type is
  `gate_observe`, and the `provsql.ess_warn_fraction` GUC warns when the
  effective sample size of the weighting collapses.
- **Conditioning operator `|` with an equality event.** `X | (Y = c)`
  conditions a random variable on an observed equality; and, since an
  aggregate is itself a random variable (a new implicit
  `random_variable = agg_token` cast), a latent can be conditioned on a
  **count**: `R | (poisson(scale * R) = count(*))`. Both route through the
  comparison operators the planner hook already rewrites.
- **Discrete rv-parametrised (latent) families.**
  `poisson(random_variable)`, `binomial(integer, random_variable)`,
  `geometric(random_variable)` and `negative_binomial(r, random_variable)`
  ship as parametric `gate_rv` leaves (the literal-argument constructors
  keep enumerating an exact categorical), unlocking the discrete conjugate
  posteriors (Gamma-Poisson, Beta-Binomial, Beta-Geometric,
  Beta-NegativeBinomial) through the same `observe` machinery.
- **Collapsed (Rao-Blackwellised) exact posterior.** For the recognised
  shape – one shared latent, one comparison per row, a discrete rv over
  the conditioned latent equalling a correlated count – the latent's
  posterior is computed **exactly** by two 1-D quadratures over the shared
  latent (the per-tuple noise marginalises to the count pmf), replacing
  the degenerating point-equality importance sampler: exact (works at
  `rv_mc_samples = 0`), `O(n² + G·K)`, about 40 ms for 100 tuples where
  the sampler was hopeless.
- **Exact conjugate posteriors.** When an evidence conjunction of
  observations matches a classic conjugate prior/likelihood pair – the
  latent a bare distribution leaf wired into one parameter slot of every
  observed leaf – the posterior is recognised and computed in **closed
  form**: exact, deterministic, and available with Monte Carlo disabled
  (`rv_mc_samples = 0`). One recognition upgrades every readout at once
  (moments, quantile, `rv_sample` draws i.i.d. from the posterior,
  `rv_histogram` and the Studio distribution curves render the exact
  density, `entropy`), and `evidence(e)` returns the **exact** marginal
  likelihood as the product of the sequential one-step predictives. The
  recognised pairs: Normal-Normal (mean), Normal-LogNormal
  (log-location), Gamma-Exponential / -Poisson / -Gamma / -Erlang
  (rate), Gamma-Pareto (tail shape), Beta-Binomial / -Geometric /
  -NegativeBinomial (success probability), and Pareto-Uniform (upper
  bound of `uniform(0, θ)`). Mixed likelihoods sharing one conjugate
  prior compose (a Gamma-prior rate observed through interleaved Poisson
  counts and Exponential gaps stays Gamma), and the update rules are a
  self-registering per-family registry like the comparator / closure
  rules. Any other shape keeps the importance-sampling path and its ESS
  diagnostics; the closed form computes exactly the estimand the sampler
  estimates, so recognition changes the method, never the answer.
- **`shapley_observe(target, evidence, payoff)`.** Attributes the shift
  from prior to posterior to each observation ("which datum moved my
  posterior most?"): the Shapley value of each `gate_observe` atom over
  the coalitional value `payoff(target | observations in S)`, a by-product
  of the same machinery (exact enumeration, capped at 12 observations).

#### Inversion-free `UCQ(OBDD)`, now over `UNION`

- **Set-semantics unions are certified jointly.** The inversion-free
  linear-time route (`provsql.inversion_free`, exact `O(|D|)` on
  hierarchical tuple-independent UCQs with self-joins) now recognises
  set-semantics `UNION`. Inversion-freeness of a union is a *joint*
  property of the whole UCQ – a relation shared between two branches can
  introduce a cross-branch inversion – so per-arm analysis does not
  suffice. A deduplicating `UNION` (lowered to an outer `GROUP BY` over an
  inner `UNION ALL` whose per-group root is the `provenance_plus` OR of the
  branch tokens) is certified by building one *synthetic merged SPJ query*
  of every arm's base atoms – arm variables offset into a single range
  table, head columns equated, each arm's `WHERE` pulled up – and running
  the inversion-free analysis on it. A relation shared between arms becomes
  a single relation symbol, so positional consistency and the precedence
  graph span the whole union (Jha–Suciu Theorem 4.2's joint condition).
- **Overlapping UCQs become tractable.** Queries such as
  `q(x) :- R(x),S(x) ∪ R(x),T(x)` (lineage `R(x) ∧ (S(x) ∨ T(x))`) now
  evaluate exactly in linear time, where a per-arm analysis – blind to the
  shared `R` – could not. Branch-disjoint unions and top-level `UNION ALL`
  arms are likewise certified. Non-inversion-free unions, `HAVING` /
  aggregate unions, nested not-yet-lowered non-`ALL` unions and non-`Var`
  head columns decline cleanly to the generic / joint-width / Möbius routes.

#### Maintained provenance mappings

- **`create_provenance_mapping(..., maintained => true)`.** A maintained
  mapping is extended automatically as rows are inserted and, crucially,
  stays correct under data modification: a delete or update rewrites a
  row's `provsql` token into a compound gate, but the mapped value remains
  keyed to the *original* input token, so evaluation still resolves it.
- **Correct temporal validity after deletes.** This is what lets a row
  deleted at time *T* keep its original validity interval bounded at *T*
  rather than losing it. Supersedes the old `create_provenance_mapping_view`
  helper, which is removed.

#### NULL semantics: SQL-conformant provenance on data with NULLs

- **`NOT IN` / `op ALL` over subqueries containing NULLs.** These were
  rewritten as if NULLs never matched, silently conflating `NOT IN` with
  `NOT EXISTS`: on `R = {1, NULL}`, `S = {NULL}`, the query
  `SELECT a FROM R WHERE a NOT IN (SELECT a FROM S)` returned both rows
  with probability 0.5 each where SQL returns none (correct Boolean
  provenance `r ∧ ¬s`, probability 0.25). The lifted removal condition
  now treats an unknown comparison as a match, per SQL's three-valued
  logic, with the NULL-free path unchanged.
- **`EXCEPT` / `EXCEPT ALL` match NULLs syntactically.** SQL set
  difference treats two NULLs as the same value; the antijoin now
  matches with `IS NOT DISTINCT FROM`, so NULL rows on the left are
  removed by NULL rows on the right (previously they survived
  unconditionally – also a wrong-result bug).
- **Comparisons over NULL random variables are unknown, not certain.**
  `WHERE v > NULL::random_variable` (or a NULL `random_variable` cell
  flowing into a lifted comparison) used to make the predicate silently
  *certain* (probability 1); it now annotates the row zero
  (probability 0), as three-valued logic prescribes.
- **`HAVING` over a NULL aggregate never passes.** The all-NULL group of
  `HAVING sum(b) > 5` used to leak a NULL provenance token (reading as
  “certainly passes” downstream); it is now the explicit zero.
- **`avg` over `random_variable` skips NULL cells.** The presence
  indicator in `avg`'s denominator counted NULL-valued rows, deflating
  the average; the new value-aware indicator drops them, matching SQL
  (the other RV aggregates were already correct).
- **Outer joins that cannot be tracked are refused.** An outer join with
  a provenance-tracked relation on a null-padded side, beyond the
  supported lowered shape, was silently treated as an inner join; it now
  raises an explicit error. Outer joins whose null-padded side is
  untracked remain supported as-is.
- **Robustness.** The deprecated `aggregation_evaluate` (a crash vector
  on NULL tokens) is removed from the SQL surface; NULL-argument guards
  were added to `provenance_evaluate_compiled`, `provenance_evaluate`,
  and `where_provenance`; `create_gate` rejects NULL children elements
  with a clear error; `agg_token` numeric casts return NULL on a
  degenerate value string.
- **Explicit zero-filtering: `provsql.nonzero` and `provsql.present`.**
  Rewritten queries may keep rows whose annotation is the circuit zero
  (antijoin arms, failed `HAVING` groups, unknown comparisons).
  `WHERE provsql.present(provenance())` restores the vanilla result set
  (the circuit evaluated in the Boolean semiring, every leaf true); the
  general `provsql.nonzero(token, semiring, mapping)` tests against a
  named semiring's zero (`'boolean'`, `'counting'`; an absent mapping
  reads every leaf as 1) or, with no semiring, against *universal*
  zero-ness – false only when the annotation is provably zero in every
  (m-)semiring under every leaf valuation, with `HAVING` comparison
  gates resolved through their possible-worlds expansion – so filtering
  on it can never contradict any downstream evaluation. Deliberately a
  per-call function, no GUC: the per-row evaluation cost stays visible.

#### Other improvements

- **Scalar sub-selects in target-list arithmetic are decorrelated.** A
  correlated scalar sublink nested inside an arithmetic expression in the
  SELECT list (e.g. `x + (SELECT ... WHERE ... = outer)`) is now lifted and
  decorrelated, so its provenance is tracked instead of falling back.
- **`JOIN` syntax is now everywhere equivalent to comma-join syntax.**
  Explicit inner joins (`a JOIN b ON ...`, including `USING` / `NATURAL`
  forms) are canonicalised to the comma-join form once, at the start of
  the rewrite, for every tracked query level and recursively for every
  nested subquery – subquery-`FROM` bodies, `EXISTS` / `IN` / `NOT IN` /
  quantified / scalar / `ARRAY` subquery bodies, CTE bodies – so every
  rewrite pass, present and future, sees one canonical shape instead of
  each pass having to handle both. A subquery body may also mix tracked
  and untracked relations (e.g. filtering the subquery through an
  untracked dimension table:
  `x NOT IN (SELECT s.x FROM tracked s JOIN dim d ON ... WHERE d.k = ...)`);
  the untracked side contributes neutral provenance, exactly as it
  would in a top-level join. Outer joins are unaffected (they keep
  their dedicated lowering), and remain unsupported inside a subquery
  body. A new `join_syntax_equivalence` regression test pins the
  guarantee: one query per feature area, run in both syntaxes, must
  produce identical results.
- **`provenance_evaluate_compiled` accepts an absent mapping.** A NULL
  provenance mapping now evaluates the circuit with every leaf read
  as 1 (the same all-leaves-1 mode `nonzero` uses), instead of
  erroring.
- **`possible_worlds` enumerates only relevant inputs.** The
  possible-worlds expansion is restricted to the input gates reachable
  from the queried root, rather than every input in the circuit store.
- **`last_eval_method` reports Möbius correctly.** The Möbius-inversion
  route is now named accurately in `last_eval_method` instead of being
  mislabelled.

#### Fixes

- **Identity-sensitive consumers see through the inversion-free
  certificate.** When the inversion-free analysis certifies a query, it
  attaches a transparent annotation wrapper to each row's provenance
  token. Consumers keyed to gate *identity* did not peel it:
  `set_prob(provenance(), p)` over a certified multi-relation query
  raised "called on non-input gate", `create_provenance_mapping` stored
  the wrapper's UUID (so `sr_*` readouts silently resolved no leaf),
  and the reachability route classifier rejected certified edge
  queries. All three now strip the wrapper (a new internal
  `provsql.strip_annotations` peels annotation chains; the
  conjunctive-leaves walker treats annotation gates as transparent).
- **A latent random variable built in a CTE stays a single leaf.** The
  provenance rewrite used to inline every CTE body at each reference, so
  a volatile RV constructor in a CTE referenced from two scopes (the
  latent-in-a-`WITH` posterior-inference pattern, `| (leaf = datum)`)
  minted independent leaves: the evidence conditioned a decoupled copy
  and the query silently returned the prior. CTE bodies that need no
  rewriting are now preserved as real CTEs, keeping SQL's
  single-evaluation `WITH` semantics (one evaluation, shared leaf). A CTE
  that must be inlined (its body itself needs rewriting) and contains
  volatile expressions referenced more than once now raises a warning
  instead of silently decoupling.
- **`avg` / `product` over categorical and mixture values.** The RV
  aggregate finalisers treated *every* mixture child as the per-row
  provenance wrap and read its first child as provenance, so
  aggregating a `categorical(...)` or a user `mixture(p, X, Y)` value
  gave wrong results. A genuine wrap is now recognised by its shape
  (three children with an `as_random(0)` else-branch); a categorical or
  user mixture counts as an ordinary scalar row. **This was a
  wrong-result bug in 1.10.0** for `avg` and `product`; the
  order-statistic aggregates (`min` / `max`), new in this release, got
  the same treatment before shipping.

#### Upgrading

`ALTER EXTENSION provsql UPDATE;` from any prior release. The
`provsql--1.10.0--1.11.0.sql` upgrade script carries the whole new SQL
surface (catalog-parity-verified against a fresh install) and ends with
the constants-cache reset the new gate types require.

## [1.10.0] - 2026-06-18

ProvSQL 1.10.0 is about exact probability evaluation for query shapes
that used to be out of reach: recursive reachability (network
reliability) compiled along a tree decomposition of the data,
a joint-width compiler for unsafe UCQs over correlated inputs, the
Möbius-inversion route that completes the safe-UCQ dichotomy, an
absorptive provenance class that makes semiring evaluation meaningful
on cyclic recursion (min-cost paths and friends), and a conditioning
surface (the `|` operator) that turns ProvSQL into a probability
calculator. HAVING gains boolean-aggregate, `array_agg` and
generalized `choose()` comparisons, and Shapley/Banzhaf computation
picks its d-DNNF construction route by cost.

#### Recursive reachability on bounded-treewidth data

- **Network reliability through a plain `WITH RECURSIVE` query.**
  Under `provsql.provenance = 'boolean'`, recursive reachability
  queries over a tracked edge relation are recognised and compiled
  along a tree decomposition of the data graph into
  deterministic-decomposable (d-D) circuits, by construction and
  certified per gate: linear size for fixed data treewidth, cyclic
  graphs native, evaluated linearly by the certificate-aware
  `independent` method. An undirected cyclic ladder with 2998
  probabilistic edges answers exactly in ~0.3 s through the plain
  recursive query, where the generic Boolean fixpoint exceeded two
  minutes at 28 edges. Any unrecognised shape (or a treewidth above
  the cap) falls back to the generic route with a notice.
- **Recognised variants.** Directed and undirected connectivity,
  deterministic edge-column filters, multi-source base arms
  (`SELECT v FROM sources`, probabilistic source sets included),
  `repair_key` BID edge blocks (compiled as native (k+1)-way
  branchings), join-defined edge subqueries with disjoint-support
  tokens, and bounded-hop reachability (the hop-counting CTE) via
  walk-length-set states.
- **Reachability aggregations.** `GROUP BY` over reach joined with a
  member relation evaluates per-group "some member reached"
  reliability exactly (one shared bottom-up sweep across all groups);
  `SELECT DISTINCT` is recognised as the GROUP BY twin;
  member-relation filters push into the planting; and self-join
  conjunctions (`FROM reach r1, reach r2 WHERE ...`) compile the
  k-terminal coverage event, giving k-terminal reliability and, under
  nonnegative min-plus, exact directed Steiner cost.

#### Absorptive provenance and cyclic recursion

- **One provenance class GUC.** The session GUCs collapse into
  `provsql.provenance = where | semiring (default) | absorptive |
  boolean`; the Boolean-assumption marker generalises to a labelled
  `assume()` gate.
- **Cyclic recursion, exactly.** Under an absorptive class, recursive
  queries on cyclic data stop at the absorptive value fixpoint and
  their tokens carry an 'absorptive' marker: accepted by absorptive
  evaluations, refused with a clear error by counting, why-provenance
  and unrestricted tropical. `sr_tropical(token, true)` (nonnegative
  min-plus) gives exact min-cost reachability on cyclic graphs;
  Viterbi (most-reliable path), max-min (widest path), Łukasiewicz
  and temporal validity ranges all read the compiled reachability
  circuits exactly.
- **Absorptive folds.** The load-time simplification rules are split
  by the semiring class that justifies them; plus-idempotence and the
  absorption laws sound in every absorptive semiring now fire under
  the absorptive class.

#### Joint-width compiler for unsafe UCQs

- **Transparent recognition.** Under Boolean provenance, unsafe UCQs
  (the genuinely #P-hard shapes) are recognised at planning time
  (`provsql.joint_width`, default on) and compiled along a joint
  decomposition of data and circuit into a certified d-D, including
  over *correlated* inputs (view-derived lineage, shared events,
  `repair_key` blocks), the regime where the treewidth of the data or
  of the circuit alone says nothing. A cheap width screen
  (`provsql.joint_max_treewidth`) declines cleanly to the standard
  route.
- **Boolean and per-answer.** Existence queries and per-answer
  `GROUP BY` / `DISTINCT` heads of any type are covered, across
  comma-list, `JOIN ... ON`, subquery and `UNION` (multi-disjunct
  UCQ) spellings, with single-relation predicates pushed into the
  gathering; a single top-down dynamic program emits one circuit root
  per answer, making a k-answer query linear in k. The materialised
  token is ordinary provenance: `shapley()`, `expected()` and every
  named probability method work on it unchanged.
- **Compile stats.** `ucq_joint_compile_stats` reports the realised
  widths and the essential-variable count mined from functional
  dependencies that hold on the gathered data.

#### Möbius inversion: the last safe-UCQ route

- **Safe by cancellation.** UCQs that are safe only because their
  #P-hard inclusion-exclusion terms carry zero Möbius value (the
  dichotomy's q9/QW witnesses) are now answered in polynomial time: a
  measure-only `gate_mobius` combines lifted-inference read-once
  islands with signed integer coefficients, while a transparent
  lineage child keeps Shapley, semiring evaluation, possible worlds
  and PROV export on the literal provenance. Takes precedence over
  joint-width when both apply; `provsql.mobius` GUC; first-class
  `'mobius'` method name; Boolean and per-answer forms.

#### Conditioning: ProvSQL as a probability calculator

- **The `|` operator.** Condition any provenance token on an event:
  `P(Q | W)` via the binary `|` (function `cond()`), whole-tuple
  conditioning via the prefix `given()`, conditioned
  `random_variable` and `agg_token` distributions (`rv | C`,
  `agg | C`, composable, with arithmetic over the conditioned
  distributions and exact analytical histograms for closed-form
  shapes), and the natural `X | (predicate)` form for every carrier.
- **Denial constraints.** The prefix `!` (function `provenance_not`)
  negates a Boolean provenance event, giving the `Q | !W`
  denial-constraint form.
- **Mixed predicates.** Regular comparisons mixed with probabilistic
  ones are accepted in WHERE/HAVING conditions; unsupported
  combinations (e.g. Shapley on a conditioned token) refuse with
  clear errors.

#### HAVING

- **Boolean aggregates.** `bool_and` / `bool_or` / `every` carry
  provenance, compare against constants via an exact two-value
  characterisation, and work bare (`HAVING bool_or(x)`,
  `NOT (every(x))`).
- **`array_agg` comparisons.** `array_agg(...) = / <> ARRAY[...]`
  over any element type via possible-worlds enumeration, following
  the aggregate's ORDER BY on every PostgreSQL version and
  reconciling PostgreSQL's two boolean text forms.
- **`choose()` over any type.** Equality comparisons of `choose()`
  over non-numeric values (booleans, dates, UUIDs, ...) through the
  value-as-text domain.
- **Certified enumerations.** When a possible-worlds expansion has
  independent contributors, it is built as a certified d-DNNF and
  evaluated exactly and linearly (AVG vs constant, arithmetic over
  several aggregates, choose-vs-text); correlated contributors keep
  their previous routes.

#### Probability engine

- **Cost-selected d-DNNF construction.** `shapley()`, `banzhaf()` and
  `shapley_all_vars()` pick among the d-DNNF constructors with the
  method catalog's cost-based chooser by default (`'auto'`; pass
  `'ladder'` to force the historical chain).
- **BID circuits everywhere.** A declarative dispatch flag routes
  `repair_key` / multivalued circuits through the Boolean rewrite for
  every Boolean-only method, so `d-tree` (and future methods) handle
  them instead of erroring.
- **Deep and shared circuits.** Semiring evaluation is memoised and
  iterative: shared sub-DAGs are no longer re-expanded per path
  (exponential worst case) and circuits as deep as the data no longer
  hit the stack-depth ceiling.

#### Robustness

- Fixed a use-after-free in compiled semiring evaluation over
  pass-by-reference carriers: every `sr_temporal` / `sr_interval_*`
  call read freed memory and could fail on larger circuits.
- Fixed `interpret-as-dd` returning probability 0 on circuits with
  De Morgan'd ORs (NOT gates were treated as leaves).
- HAVING `array_agg(bool)` vs a constant bool array no longer always
  fails, and the comparison no longer depends on the executor's row
  order (PostgreSQL 16+ masked this by pre-sorting ordered-aggregate
  input).

#### Documentation

- The probability chapter is reorganised user-workflow-first and
  gains a tractable-cases grid (data, annotation, query class, data
  complexity, mechanism) covering all routes, with the method
  catalogue completed.
- New Conditioning chapter; case study 7 restructured into parts A/B/C
  (cyclic reachability through the absorptive class, the
  bounded-treewidth reliability route, joint-width and Möbius); new
  case study 8, "ProvSQL as a probability calculator", notebook-first.
- A floating button (and `\` shortcut) collapses the documentation
  sidebar; sitemap, per-page meta descriptions and Open Graph tags
  across the site.

#### Development

- `make coverage` builds a gcov-instrumented extension, runs the
  suite in a throwaway cluster and reports line and never-called
  function coverage.

## [1.9.0] - 2026-06-06

ProvSQL 1.9.0 brings broad support for subqueries outside FROM and for
outer joins, a redesigned probability engine built around a method
catalog with a cost-based chooser and user-requested guarantees, exact
probability evaluation for a wide range of HAVING aggregate
comparisons, SQL-faithful empty-group and NULL aggregation semantics,
native arithmetic on aggregation results, and a WebAssembly build that
powers the in-browser ProvSQL Playground.

#### Subqueries and outer joins

- **Subqueries outside FROM.** `EXISTS`/`NOT EXISTS`, `IN`/`NOT IN`,
  quantified comparisons (`op ANY` / `op ALL`, row `IN`), scalar
  subqueries, and `ARRAY(SELECT ...)`, correlated or not, are now
  internally decorrelated and rewritten with the proper (m-)semiring
  provenance: value bodies through `choose()` with an
  at-most-one-row gate, aggregate bodies (`count`, `sum`, `avg`,
  `min`, `max`) through the aggregate over the outer-join group,
  semijoins and antijoins through count-predicate lowerings (so
  `NOT IN` carries the same antijoin provenance as the equivalent
  `EXCEPT`). The subquery body may involve a single
  provenance-tracked relation or join several as a comma-separated
  FROM list; `SELECT DISTINCT` bodies, `ORDER BY ... LIMIT 1`
  (argmax) bodies, several coalesced subqueries, aggregate bodies
  compared against outer columns, and untracked outer FROMs are all
  handled. Bodies touching no tracked relation pass through to
  PostgreSQL untouched.
- **Outer joins.** `LEFT`, `RIGHT` and `FULL` joins are lowered to
  their matched and null-padded antijoin arms, capturing the
  non-monotone 0-match world; `EXCEPT` / `EXCEPT ALL` provenance is
  corrected to NOT-IN semantics.
- **SQL-faithful aggregate NULL handling.** `count(expr)`, `sum`,
  `min`, `max` and `avg` now ignore NULL inputs as SQL requires;
  `count(*)` still counts rows.

#### Probability evaluation

- **Method catalog and cost chooser.** Probability-method dispatch is
  rebuilt as a catalog of strategies under a unified cost-based
  chooser (a lazy uniform-cost search over feature-acquisition and
  method-execution costs, with calibrated constants and speculative
  execution that budgets a candidate at the next-best method's cost
  and escalates on overrun).
- **Guarantee-first evaluation.** Request `exact`, relative
  `(eps, delta)`, or additive `(eps, delta)` and let the chooser pick
  the cheapest admissible method; every approximate method shares one
  `key=value` argument grammar and emits a machine-readable
  approximation-guarantee NOTICE. The new `provsql.last_eval_method`
  GUC reports what actually ran, down to the resolved external tool
  (`compilation:d4`, `wmc:ganak`).
- **New methods.** `karp-luby` (the DNF FPRAS, with the
  Dagum-Karp-Luby-Ross self-adjusting stopping rule and stratified
  sampling), `stopping-rule` (whole-circuit relative-error FPRAS),
  `sieve` (exact inclusion-exclusion over monotone DNFs), and
  `d-tree` (anytime probability interval bounds after
  Olteanu-Huang-Koch, on arbitrary circuits, with the new
  `probability_bounds` SQL function).
- **Exact HAVING aggregate probabilities.** Closed-form and exact
  evaluators for `HAVING` comparisons over `COUNT`, `SUM`, `MIN`,
  `MAX` and `AVG`: safe (hierarchical) joins at arbitrary depth,
  cross-product joins, `repair_key` BID blocks, branch-spanning sums
  over UNION/EXCEPT contributors, numeric/float aggregates via
  decimal scale-to-integer, constant arithmetic folded into the
  threshold, and comparisons combining several aggregates resolved by
  possible-worlds enumeration. `COUNT(DISTINCT ...)` in HAVING is fixed, and aggregates that no
  exact arm covers fall back to an approximation-safe sampling route
  rather than erroring.

#### Aggregation semantics and arithmetic

- **Empty groups, SQL-faithfully.** Scalar (ungrouped) aggregations
  are now tagged in the circuit so true-on-empty predicates
  (`count(*) = 0`, `sum(x) IS NULL`…) evaluate correctly in every
  possible world; `count(col)` with NULLs, `HAVING ... IS [NOT] NULL`
  on groups with NULL-valued rows, and moments/support of `agg_token`
  `min`/`max` (conditioned on a non-empty group, so they stay finite)
  are all handled.
- **Arithmetic on aggregation results.** `agg_token` gains native
  `+ - * /`, unary `-`, and aggregate-vs-aggregate comparisons,
  building `gate_arith` circuits that carry the computed value (so
  query results still display `value (*)`), with comparisons over the
  results evaluated exactly where possible.

#### SQL surface and usability

- `add_provenance` and `create_provenance_mapping` are idempotent
  (NOTICE-and-return when already done).
- New `setup_search_path()` helper plus an installation-time advisory
  when `provsql` is missing from the default `search_path`; the
  `random_variable` to `uuid` cast is demoted to ASSIGNMENT so it no
  longer shadows operator resolution.
- The SQL `probability_benchmark` helper (added in 1.7.0) is removed;
  ProvSQL Studio's per-tool-timeout probability benchmark supersedes
  it.
- Sessions that run `CREATE EXTENSION provsql` themselves no longer
  end up with a stale constants cache that silently disabled the
  subquery rewrites until reconnect.
- `provenance()` inside a subquery expression now raises a clear
  error, and hand-made `provsql` columns are rejected instead of
  crashing.

#### ProvSQL in the browser

- The extension compiles to WebAssembly and runs inside
  [PGlite](https://pglite.dev/) entirely client-side: a single-process
  circuit store (`PROVSQL_INPROCESS_STORE`) replaces the background
  worker and shared memory, and subprocess-free builds
  (`PROVSQL_NO_SUBPROCESS`) fall back to the in-process compiler. This
  powers the **ProvSQL Playground**
  ([provsql.org/playground](https://provsql.org/playground/)): the
  full ProvSQL Studio, including its new notebook mode, with no
  installation. Reproducible build under `wasm/`, driven by
  `make wasm` / `make playground`.

#### Docker image

- The demonstration image now bundles the ganak and sharpsat-td
  weighted model counters and ships the tutorial and case-study
  databases pre-seeded (switchable from Studio's connection chip).

#### Robustness

- Fixed a heap overflow in the where-provenance column map (the
  long-standing flaky macOS crash), a backend segfault on NULL
  provenance-mapping values, and pathological-circuit recursion now
  errors cleanly via stack-depth guards instead of crashing the
  backend.

## [1.8.0] - 2026-05-27

ProvSQL 1.8.0 expands the knowledge-compilation backend with an
inversion-free compilation path and warm compiler servers, makes the
external-tool set fully data-driven through a registry, and fixes
several correctness and robustness issues.

#### Knowledge compilation

- **Inversion-free compilation.** ProvSQL now recognises the
  inversion-free class of queries (Jha & Suciu, ICDT 2011) and compiles
  their provenance directly to a structured d-DNNF in linear time,
  bypassing a general knowledge compiler for probability evaluation. The
  certified class covers non-integer order keys, deterministic
  (non-tracked) relations, and SPJ / nested-view flattening. It is
  exposed as the `inversion-free` probability method, taken automatically
  by the default method once the root is certified, and surfaced by the
  new SQL `annotate(uuid, text)` / `inversion_free_key(text, text, int)`
  and a transparent `annotation` provenance gate carrying the
  tractability certificate.

- **Warm knowledge-compiler servers (KCMCP).** External compilers and
  model counters can now run as long-lived server processes that ProvSQL
  reaches over a socket, avoiding per-call process startup. A tool
  registered with `kind = 'kcmcp'` is reached at a fixed `unix:` /
  `host:port` endpoint, or ProvSQL launches and supervises the server
  itself (`managed` mode) through a background worker and the new
  `provsql.kcmcp_server` setting. The framed wire protocol (compile and
  weighted model counting over DIMACS CNF, with cancellation, progress,
  and version / compression negotiation) is documented in the developer
  manual; `tdkc --kcmcp` is a reference server.

- **Automatic compiler selection.** `compilation()` can be called with no
  argument and picks the highest-preference compiler currently available
  on the backend; the compile fallback and the no-argument weighted
  model-counting path select tools the same way. d4 (d4v2) can compile
  directly from ProvSQL's native circuit (BC-S1.2) rather than a Tseytin
  CNF.

- **Stronger circuit simplification.** The on-load identity folding
  (`provsql.simplify_on_load`) now folds Boolean absorption and semiring
  identities to a joint fixpoint, alternating the two until the circuit
  stops changing rather than collapsing once at the end. This exposes
  absorptions that surface only after a single-wire collapse, so
  cross-product / high-degree self-join lineages (e.g. `SELECT DISTINCT 1
  FROM e a, e b`) whose sum-of-products would otherwise be exponential
  collapse to a single OR, making them tractable to evaluate.

#### External-tool registry

- **Registry.** External compilers, model counters and KCMCP servers are
  managed through a first-class registry exposed as the `provsql.tools`
  view, with superuser-only mutators `register_tool`, `unregister_tool`,
  `set_tool_enabled` and `set_tool_preference`. A tool is fully
  data-driven (operations, input/output formats, command template),
  so the probability dispatchers carry no per-tool code. Registrations
  persist in a `pg_dump`-carried configuration table and survive
  dump/restore.

- **Security.** `provsql.tool_search_path` is now superuser-only
  (`PGC_SUSET`): since it dictates where the server's OS user looks for
  tool executables, a non-superuser setting it would amount to arbitrary
  code execution as the server account.

#### Bug fixes

- **`possible-worlds` overflow.** The method used a 32-bit shift
  (`1 << n`) when enumerating worlds, which overflowed and returned a
  wrong probability for circuits with 32 or more inputs; the shift is now
  64-bit.

- **`WITH RECURSIVE`.** Fix a planner-hook crash on a recursive query
  when `provsql.active` is off, and an OID error when a recursive CTE is
  referenced in two `UNION` arms.

- **Where-provenance with NULLs.** Fix where-provenance on relations with
  NULL-valued columns, and give a clearer error for untraceable input
  gates.

- **Cancellation / timeout messages.** An interrupted probability
  computation now surfaces PostgreSQL's native cancellation / statement
  timeout message instead of a generic “Interrupted”.

#### Studio

- **Studio 1.4.0.** The companion ProvSQL Studio release adds a Tools
  panel managing the new registry, drives every tool picker from
  `provsql.tools`, and renders the inversion-free certificate as an
  **IF** badge.

## [1.7.1] - 2026-05-24

- Fix a bug where a backend that first planned a query before the
  provsql extension was fully available (e.g. a pooled connection
  predating `CREATE EXTENSION`, or one active during `ALTER EXTENSION …
  UPDATE`) could permanently stop tracking provenance, silently returning
  results without the provsql column for the rest of the session. Failed
  constant-cache lookups are no longer memoized, so affected backends
  recover automatically.

## [1.7.0] - 2026-05-24

Major release headlining two additions: a **knowledge-compilation
surface** that opens up ProvSQL's probability backend to a wide
range of external compilers and model counters with full
introspection of every intermediate artifact, and **provenance for
recursive queries** (`WITH RECURSIVE`) lowered transparently to a
provenance fixpoint on PostgreSQL 15+.

This is a pure SQL-surface release on the upgrade path: no new gate
types (the persisted `provenance_gate` enum is unchanged), no mmap
circuit-format change, and no in-place migration of existing tracked
relations. `ALTER EXTENSION provsql UPDATE` from 1.6.0 only installs
the new functions and replaces the body of the `circuit_subgraph`
introspection helper.

#### Knowledge compilation

A new family of functions exposes every stage of the pipeline behind
`probability_evaluate`, so a query's Boolean provenance can be
compiled, inspected, and round-tripped against external tools:

- **CNF / d-DNNF introspection.** `tseytin_cnf(token)` returns the
  exact DIMACS CNF (Tseytin transformation) the extension feeds to
  external counters, with optional weight lines and `c input`
  comments; `tseytin_cnf_mapping` / `tseytin_cnf_mapping_json` map
  each DIMACS variable back to its provenance input.
  `compile_to_ddnnf(token, compiler)` returns the compiled d-DNNF in
  the c2d / d4 `.nnf` interchange format (same variable numbering as
  the CNF), `compile_to_ddnnf_dot` renders it as GraphViz DOT, and
  `ddnnf_stats` reports its structural statistics (node / edge / gate
  counts, smoothness, depth, treewidth, compile time) as `jsonb`.
- **Tree-decomposition introspection.** `tree_decomposition_dot(token)`
  renders the min-fill decomposition used by the in-process compiler,
  annotated with its treewidth.
- **More compilers and counting backends.** New external d-DNNF
  compilers `d4v2` and **Panini** (KCBox) with target languages OBDD,
  OBDD[AND], and Decision-DNNF (R2-D2 / CCDD were evaluated and
  dropped: their kernelize nodes break d-DNNF decomposability). New
  weighted-model-counting backends **Ganak**, **SharpSAT-TD**, and
  **DPMC** join `weightmc` under the `wmc` umbrella. In-process
  production routes `tree-decomposition`, `interpret-as-dd`, and
  `default` round out the choices.
- **`provsql.fallback_compiler` GUC.** Selects the compiler `makeDD`
  falls back to after `interpretAsDD` and tree-decomposition both
  decline (default `d4`).
- **`tool_available(name)`.** Reports whether an external tool
  resolves on the backend's PATH, honouring `provsql.tool_search_path`
  and using the same resolver the compilers and counters consult, so
  the answer matches what a subsequent `probability_evaluate` would
  see.
- **`probability_benchmark(token)`.** Times every probability-
  evaluation method on one circuit (independent, possible-worlds,
  tree-decomposition, Monte-Carlo, each compiler, each WMC backend),
  capturing per-method errors so the comparison table is always
  complete.
- **Backend hardening.** The compiled d-DNNF is simplified after
  external compilation, gates are iterated in a deterministic order,
  WMC result-line parsing scans right-to-left to tolerate trailing
  diagnostics, and `circuit_subgraph` now reports the longest-path
  (canonical circuit) depth rather than the shortest-path distance.

#### Recursive queries (`WITH RECURSIVE`)

The planner hook now lowers a recursive CTE whose body touches
provenance-tracked relations into a naive bottom-up provenance
fixpoint (the `eval_recursive` driver), evaluated through ProvSQL's
normal rewriting so the recursive join yields `times`, the untracked
base yields `gate_one`, and the `UNION` yields the `plus` merge of
alternative derivations.

- On **acyclic** input the structural fixpoint is reached and the
  circuit is the universal provenance, sound for any semiring.
- On **cyclic** input under `provsql.boolean_provenance` (an
  absorptive setting) evaluation stops at the value-fixpoint bound,
  yielding a circuit sound for absorptive evaluation; otherwise a
  `max_iter` guard trips.
- Gated to PostgreSQL 15+ (the lowering uses `pg_get_querydef` and
  `pg_analyze_and_rewrite_fixedparams`); on earlier majors recursive
  CTEs over tracked relations keep raising the unsupported error.
- Unsupported recursion shapes are rejected cleanly: a recursive term
  carrying a set-returning function in its target list now raises the
  unsupported error instead of crashing the planner.

#### Correctness and robustness fixes

- **MMap worker out-of-bounds.** The background worker's
  `getChildren` handler took `&children[0]` on a leaf gate's empty
  child vector (undefined behaviour, fatal under a libstdc++
  assertions build); it now uses `children.data()`.
- **`foldSemiringIdentities` single-wire collapse.** Parents are
  rewired instead of duplicating a shared input leaf, fixing
  over-counting of non-read-once probabilities under
  `provsql.boolean_provenance`.
- **Safe-query PK-FD key collision.** PK-FD safe queries now group on
  the FD-determined value, so colliding keys stay read-once.
- **UNION mixing untracked and tracked branches.** The untracked
  branch synthesises `gate_one()` instead of raising.
- **`count_cmp` Poisson-binomial pre-pass** generalised to product /
  monus contributors with disjoint private leaves, not just single
  input leaves.
- **External-tool cancellation.** Tools run in their own process
  group and are `SIGKILL`ed on cancel, so `statement_timeout` is
  honoured; an RAII guard removes the temp directory on throw (no
  `/tmp` leak).

#### Continuous random variables

`expected` / `variance` / `moment` / `central_moment` / `support` /
`rv_sample` now also apply to `agg` and `semimod` gates, extending the
moment / sample / profile surface over aggregated random variables.

#### Window functions (documented limitation)

Window functions remain **unsupported**: they execute and carry tuple
provenance through, but the windowed computation gets no aggregate-
provenance semantics. `process_query` now emits a warning once per
rewritten query level that uses window functions over tracked
relations, and a top-level window function forces the
`classify_top_level` verdict to OPAQUE.

#### Documentation

New **knowledge-compilation** user-manual chapter walking the full
`SQL → circuit → CNF → d-DNNF → probability` pipeline, and **Case
Study 7** (peer-review assignment and knowledge compilation, with a
PG15+ recursive-reachability section) with a pg_regress fixture. A
case-study overview page surfaces the up-to-date feature-coverage
matrix.

#### Upgrade

`ALTER EXTENSION provsql UPDATE` from 1.6.0 installs the new functions
and replaces `circuit_subgraph`; no enum or mmap-format change, and no
metadata migration. The `extension_upgrade` regression canary now
exercises the 1.7.0 surface (`tseytin_cnf_mapping`, `tool_available`)
on the full 1.0.0 → 1.7.0 upgrade chain.

## [1.6.0] - 2026-05-17

Major release headlining the **safe-query rewriter for hierarchical
conjunctive queries** behind the new `provsql.boolean_provenance`
GUC. When the rewriter accepts a query, the resulting circuit is
read-once and `probability_evaluate(prov, 'independent')` runs in
linear time -- replacing the dDNNF / tree-decomposition / external
knowledge-compiler fallback on this class of queries. Six FD-aware
extensions broaden the rewriter's reach beyond the textbook
hierarchical-CQ class to constant-selection, PK FDs, deterministic
relations, PK-unifiable / disjoint-constant self-joins, and FD
closure on the union-find. A query-time TID / BID / OPAQUE
classifier surfaces the per-row independence kind of every result
through `provsql.classify_top_level`, and a TID / BID propagation
layer extends that classification through views, CTAS / `SELECT
INTO` / matview, and INNER / CROSS join syntax.

The gate ABI is extended (one new gate type appended, no
renumbering of older values); the mmap circuit format gains a
fifth per-database file (`provsql_table_info.mmap`) and the
record carries optional ancestor metadata. An
`ALTER EXTENSION provsql UPDATE` from 1.5.0 cleans up the
per-table provsql column shape (drops the auto-named UNIQUE
constraint, drops the DEFAULT, installs the new
`provenance_guard` trigger) but does NOT auto-seed
`provsql_table_info` / ancestor metadata for pre-existing tracked
relations; they land at OPAQUE-by-omission, which is the
conservative outcome (the safe-query rewriter then refuses to fire
on them rather than silently asserting an independence
classification the upgrade script cannot verify). To opt a
pre-existing relation in after the upgrade, the user runs
`set_table_info(t::regclass::oid, 'tid')` plus
`set_ancestors(t::regclass::oid, ARRAY[t::regclass::oid])` for a
TID relation, or `set_table_info(t::regclass::oid, 'bid',
ARRAY[<col_attnos>]::int2[])` plus the same `set_ancestors` for a
relation that was `repair_key`'d in 1.5.0.

#### Safe-query rewriter

A new opt-in pre-pass at the head of `process_query`, gated on
`provsql.boolean_provenance` (default `off`), recognises hierarchical
conjunctive queries (Dalvi & Suciu's “safe queries”) and emits a
factored Boolean circuit whose probability can be computed in
linear time by the existing `'independent'` method.

- **Detector** -- `find_hierarchical_root_atoms` in
  `src/safe_query.c` builds the variable-equivalence union-find,
  identifies the hierarchical root variable, and lays out the
  per-atom inner `SELECT DISTINCT` wraps plus the column-pushdown
  slots for every shared class.
- **Rewriter** -- `rewrite_hierarchical_cq` wraps each atom in
  its own inner `SELECT DISTINCT` Query and joins the wraps at
  the outer level. Each per-row provenance becomes a
  `gate_times` over `gate_plus` subterms, one plus per atom over
  the matching base rows -- a read-once formula by construction.
- **Marker** -- the new `gate_assumed_boolean` gate type (one
  append to the persisted `gate_type` enum) wraps every
  rewritten root so subsequent consumers know the circuit comes
  from a Boolean rewrite. Semirings that do not admit a
  homomorphism from Boolean functions refuse to run on
  `assumed_boolean` -rooted circuits.
- **Multi-component path** -- disconnected component splits
  `q :- A(x), B(y)` re-route through `rewrite_multi_component`,
  which Cartesian-joins one inner sub-Query per component and
  recurses each component through Choice A.
- **Partial-coverage groups** -- when some shared class touches
  only a subset of atoms, the detector folds those atoms into an
  inner `GROUP BY` sub-Query that aggregates the partial-coverage
  variables away ; the outer `Choice A` re-entry then handles the
  inner Query on its own.
- **Column pushdown** -- every fully-covered class is exposed as
  an extra slot in each atom's wrap targetList, so the rewriter
  handles arbitrary multi-class shapes (not just the canonical
  single-root flavour).
- **Atom-local WHERE pushdown** -- single-atom WHERE conjuncts
  ride into the corresponding atom's inner wrap before the
  `DISTINCT`; multi-atom conjuncts stay at the outer level.
- **BID block-key alignment** -- when an atom is BID, the
  rewriter verifies that every block-key column survives in the
  wrap's projection and refuses (rather than mis-factoring) if
  any key column is dropped.
- **Bridge case** -- bridging-connected groups (partial-coverage
  signatures that overlap on a single root atom) merge into a
  single inner group rather than failing the detector.
- **Transitive root joins** -- when the user writes
  `a.x = b.x AND a.x = c.x` but not `b.x = c.x`, the multi-
  component rewriter synthesises the missing intra-group
  equality so the inner wraps preserve per-x granularity.
- **Refuse unsound semirings** -- semirings that do not admit a
  homomorphism from Boolean functions (counting, formula…)
  raise on `assumed_boolean` -rooted circuits ; `boolean`,
  `boolexpr`, `which`, `why`, `how`, the tropical / Viterbi /
  Łukasiewicz / min-max / interval-union evaluators are allowed.

The rewriter is row-count-preserving for queries that have an
outer `GROUP BY` or top-level `DISTINCT` (the candidate gate
refuses otherwise). Two regression entry points exercise the
end-to-end behaviour: `test/sql/safe_query_*.sql` (twelve files
covering the rewriter, pushdown, semirings, FD-aware extensions,
self-joins, BID, view descent, INNER JOIN, ancestry-disjointness)
and `test/bench/safe_query_bench.sql` (26 hierarchical shapes
benchmarked OFF vs ON).

#### FD-aware extensions

Six extensions on top of the base hierarchical-CQ detector, each
recognising a query class the textbook check refuses but the
gate-level circuit is still read-once :

1. **Constant-selection elimination.** A `B.x = 2` conjunct pins
   the entire union-find class for `x` to a literal, drops the
   now-redundant cross-atom equijoins, and routes the pinned
   atom through the multi-component path.
2. **PK / NOT-NULL UNIQUE FDs.** A `PRIMARY KEY` (or
   NOT-NULL `UNIQUE`) on a relation lets the rewriter drop
   FD-determined columns from atom-set membership. The textbook
   H-query `R(x), S(x,y), T(y)` becomes hierarchical when `S`
   has a PK on `x`.
3. **Deterministic-relation transparency.** Relations without a
   `provsql` column carry probability-1 tuples and contribute
   nothing to the gate-level circuit ; the detector treats them
   as transparent, factoring queries like `A ⋈ DimP ⋈ DimC`
   that are hierarchical modulo the deterministic dimensions.
4. **FD closure on the union-find.** A triangle CQ with PKs on
   two endpoints (`R(a PK, b), S(b, c), T(c PK, a)`) has
   FD-reduced atom-sets that are pairwise nested-or-disjoint --
   the detector applies both PK FDs through the union-find
   closure and accepts the query via per-atom anchors.
5. **PK-unifiable self-joins.** Two RTEs over the same relation
   whose PK columns are pairwise equated through the union-find
   refer to the same tuple ; the rewriter collapses the
   duplicate RTEs into a single atom before the candidate gate's
   shared-relid bail.
6. **Disjoint-constant self-joins.** When two RTEs over the same
   relation carry mutually-exclusive `Var = Const` predicates
   (e.g., `r1.kind = 'A' AND r2.kind = 'B'`), the rewriter
   certifies the pair as disjoint and emits each as its own
   inner `DISTINCT` wrap.

#### Query-time TID / BID / OPAQUE classifier

A new `src/classify_query.{c,h}` exposes
`provsql_classify_query(Query *)` and the `provsql.classify_top_level`
GUC (default `off`). When enabled, the planner-hook emits a
per-query `NOTICE` of the form
`ProvSQL: query result is <kind> (sources: <relations>)` where
`<kind>` is one of TID / BID / OPAQUE. Scope includes :

- **Single source through `RTE_SUBQUERY` descent** -- view bodies
  inlined by PG's parser and inline `FROM (SELECT …)` subqueries
  contribute their underlying relation through the recursive
  walker.
- **UNION ALL of disjoint TID legs** -- a fully-`UNION ALL` tree
  of legs each TID over pairwise-disjoint relid sets promotes to
  TID with the cumulative source list.
- **Independent-TID joins** -- `n_meta >= 2` queries no longer
  collapse to OPAQUE. When every source is TID and the
  registered ancestor sets (see below) are pairwise disjoint,
  the result is promoted to TID.
- **BID projection preservation** -- `n_meta == 1` BID sources
  stay BID through `SELECT k FROM bid_t` (block-key column
  kept, resolved transitively through subquery TLEs) and
  downgrade to OPAQUE when the block-key column is dropped.
- **GROUP BY block-key promotion** -- `SELECT k FROM bid_t
  GROUP BY k` collapses to TID (one row per block, each row's
  provenance is its block's key token, an independent
  `gate_input`).
- **ANSI INNER / CROSS JoinExpr descent** -- the shape gate
  accepts `JoinExpr` fromlist entries when
  `jointype == JOIN_INNER`, recursing into both arms to reach
  the underlying `RangeTblRef`s. Outer joins (`LEFT` / `RIGHT`
  / `FULL`) stay OPAQUE because their NULL-padding rows break
  per-row independence.

Studio's `db.py` probes every view at schema-panel load with
`provsql.classify_top_level = on` set inside a SAVEPOINT-wrapped
transaction and surfaces the captured kind on the schema-panel
PROV pill.

#### TID / BID propagation through derived relations

The per-relation metadata that gates the safe-query rewriter now
flows through view / CTAS / matview / `SELECT INTO` derivations.

- **View descent in the safe-query rewriter.** A pre-pass at the
  head of `try_safe_query_rewrite` inlines simple `RTE_SUBQUERY`
  fromlist entries (PG-rewritten view bodies, inline `FROM`
  subqueries) into the outer rtable so the detector and
  rewriter see a flat list of base relations. A subquery is
  “simple” when it's a flat conjunctive `SELECT` with no
  kind-altering features, no LATERAL / security-barrier member
  RTEs, and a target list of plain base-level `Var`s. Fixed-
  point loop handles nested views.
- **`INNER` / `CROSS` JoinExpr flattening.** A second pre-pass,
  running before subquery inlining, dissolves every `INNER` /
  `CROSS` `JoinExpr` in any fromlist -- outer or recursively
  inside any `RTE_SUBQUERY` body -- into flat `RangeTblRef`s plus
  AND-merged `ON`-clauses. Refuses outer joins, aliased joins,
  and `USING` clauses (all three require resolving columns
  through `joinaliasvars` -- the same complexity PG's own
  subquery pull-up handles).
- **Per-table base-ancestor registry.** The existing
  `ProvenanceTableInfo` mmap record gains `ancestor_n` +
  `ancestors[64]` fields tracking the original base
  `add_provenance` / `repair_key` relations a derived table's
  atoms ultimately come from. Three IPC opcodes (`A` set, `a`
  get, `R` remove), a parallel `provsql_lookup_ancestry`
  backend cache, and SQL surface (`set_ancestors`,
  `remove_ancestors`, `get_ancestors`). `add_provenance` and
  `repair_key` auto-seed `{self}`.
- **CTAS / `SELECT INTO` / matview lineage hook.** A new
  `ProcessUtility_hook` intercepts every `CreateTableAsStmt`,
  classifies the inner Query, and (when the inner SELECT
  projects a `provsql` column from a tracked, non-OPAQUE
  source) populates the new relation's kind + transitive
  ancestor union and installs `provenance_guard` via SPI.
  Matviews skip the trigger install (PG forbids triggers on
  them ; matview content only changes through `REFRESH
  MATERIALIZED VIEW`, which re-runs the inner SELECT). BID
  block-key columns are aligned to their output `resno` via
  target-list walk ; demotes to TID if any key column is
  dropped.
- **Ancestry-based disjointness gate.** The safe-query
  candidate gate now rejects any pair of RTEs with different
  relids whose registered ancestor sets overlap -- catches the
  case the syntactic shared-relid bail misses (a CTAS-derived
  table joined with one of its source tables, or two CTAS-
  derived tables sharing a base ancestor through different
  relids).

#### HAVING-COUNT cmp pre-pass

A new probability-evaluation pre-pass handles `HAVING COUNT(*)
> k` -style cmps analytically via the Poisson-binomial DP rather
  than enumerating possible worlds. Gated on the hidden
  `provsql.cmp_probability_evaluation` GUC (default `on` ;
  unregistered name space, mostly intended for benchmark A/B).

#### Boolean-identity peephole

A new `foldBooleanIdentities` pass runs at circuit-load time when
`provsql.boolean_provenance` is on. Three rules :

- **Idempotence** : `gate_plus(x, x, …) → gate_plus(x, …)`.
- **Plus-with-one absorber** : a `gate_plus` whose children
  include the Boolean `one` collapses to `one`.
- **Absorption** : `gate_plus(x, gate_times(x, …)) → x` on the
  UNION-dominated-pair pattern.

The pass leaves a per-gate flag so consumers know which gates
came through the Boolean rewrite. It is layered on top of the
universal peephole pass introduced in 1.5.0 and gated on the
same `provsql.simplify_on_load` GUC.

#### Per-table metadata store

A new fifth mmap file per database (`provsql_table_info.mmap`)
stores per-relation TID / BID / OPAQUE classification plus
multi-column BID block-key columns and the new ancestor set.
SQL surface :

- `set_table_info(relid, kind, block_key)` -- set or upsert a
  relation's kind ; preserves the ancestor half.
- `remove_table_info(relid)` -- tombstone the whole record.
- `get_table_info(relid)` -- return `(kind, block_key)` or NULL.
- `set_ancestors(relid, ancestors)` -- set or upsert the
  ancestor half ; preserves the kind half.
- `remove_ancestors(relid)` -- clear the ancestor half.
- `get_ancestors(relid)` -- return `oid[]` or NULL.

A `cleanup_table_info` event trigger on `sql_drop` removes the
metadata when a tracked relation is dropped outside of
`remove_provenance`. `repair_key` now accepts multi-column
keys (`repair_key('t', 'k1, k2')`).

A per-backend cache (sorted-array, binary-searched) amortises
the IPC across repeated lookups in the planner hot path and is
invalidated through PostgreSQL's relcache invalidation
channel, so concurrent `add_provenance` / `repair_key` /
`remove_provenance` in other backends are reflected without
polling.

#### Studio companion release

ProvSQL Studio 1.2.0 ships in parallel on PyPI as
`provsql-studio==1.2.0` ; minimum required extension version is
1.6.0. The new Studio features include the Boolean-provenance
mode toggle (session-sticky across the Studio backend), the
TID / BID / OPAQUE result pill on the result-table `provsql`
column header, the per-relation TID / BID schema sub-pills, and
the schema-panel row-click `SELECT * FROM <rel>` insertion.

#### GUCs

- `provsql.boolean_provenance` (default `off`): opt-in
  safe-query rewriter. When `on`, every hierarchical CQ that
  matches the candidate gate is rewritten into a read-once
  Boolean circuit.
- `provsql.classify_top_level` (default `off`): emit a per-
  query `NOTICE` describing the result's TID / BID / OPAQUE
  kind plus the contributing tracked sources.
- `provsql.cmp_probability_evaluation` (default `on`, hidden):
  Poisson-binomial DP for HAVING-COUNT cmps.

#### Fixes

- Querying a view that projects the `provsql` column raised
  `no relation entry for relid N` on PostgreSQL 14 and 15.
  Those versions leave legacy `OLD` / `NEW` rule-placeholder
  RTEs (`RTE_RELATION`, relkind `v`, `inFromCl = false`) in
  any view body's range table; the planner-hook walker
  mistook them for real source relations and added Vars the
  planner had no `RelOptInfo` for. PG 16 removed the
  placeholders, masking the bug on newer servers. ProvSQL
  1.6.0 filters them in `get_provenance_attributes` and in
  the new safe-query subquery-inliner, so view-based
  provenance queries work uniformly across PG 10-18.

## [1.5.0] - 2026-05-14

Major release headlining first-class **continuous random-variable
columns** and a hybrid analytic + Monte Carlo evaluator. The gate
ABI is extended (three new gate types appended; no renumbering of
older values); the mmap circuit format is otherwise compatible
and an `ALTER EXTENSION provsql UPDATE` is sufficient.

### First-class random variables

A new `random_variable` type (a thin UUID wrapper,
binary-coercible with `uuid`) carries a probability distribution
per row.  Constructors live in the `provsql` schema:

- `provsql.normal(μ, σ)`, `provsql.uniform(a, b)`,
  `provsql.exponential(λ)`, `provsql.erlang(k, λ)` for the four
  continuous families;
- `provsql.categorical(probs, outcomes)` for discrete categorical
  random variables;
- `provsql.mixture(p, x, y)` (two overloads: shared Boolean gate
  vs ad-hoc Bernoulli probability) for probabilistic mixtures;
- `provsql.as_random(c)` for deterministic point-mass lifts.

Implicit casts from `integer`, `numeric`, and `double precision`
to `random_variable` make `WHERE reading > 2` work without an
explicit wrapper. Arithmetic operators `+ - * /` and unary `-`
build `gate_arith` over the operands; comparison operators
`< <= = <> >= >` are intercepted at planning time and rewritten
into `gate_cmp` calls conjoined into each row's provenance.

The new gate types `gate_rv`, `gate_arith`, `gate_mixture` are
appended to the `gate_type` enum (with a parallel append to the
SQL `provenance_gate` enum). `gate_value` gains a float8 mode
parsed via `extract_constant_double` in `having_semantics.cpp`.

### Hybrid analytic + Monte Carlo evaluation

A three-stage evaluator decides every probabilistic query
analytically where possible and falls back to Monte Carlo
otherwise:

- **`RangeCheck`** propagates support intervals through
  `gate_arith` and tests every `gate_cmp` against the propagated
  interval; decidable comparators collapse to Bernoulli leaves.
  A joint AND-conjunction pass intersects per-variable intervals
  across conjuncts before the decision.
- **`AnalyticEvaluator`** computes the closed-form CDF for any
  single-distribution `gate_cmp` (Normal via `erf`, Uniform by
  arithmetic, Exponential by `log1p`/`expm1`, Erlang via the
  regularised lower incomplete gamma).
- **`Expectation`** semiring runs analytical mean / variance /
  moments per distribution with structural-independence
  detection on `gate_arith TIMES` via a `FootprintCache`.

The **`HybridEvaluator`** simplifier folds family-preserving
combinations (normals close under linear combination; sums of
i.i.d. exponentials with the same rate fold to Erlang; the
affine shapes `-N`, `-U`, `c+N`, `c-N`, `N-c`, `c-U`, `U-c`,
`U+c` fold via a `MINUS → PLUS` canonicalisation plus a uniform
shift-closure rule; `c·X`-style shifts thread through mixtures
and categoricals; single-child arith roots and semiring
identities collapse; deterministic `gate_arith` subtrees are
folded to `gate_value` at load time). The **island decomposer**
splits multi-cmp queries into independent sub-problems on
shared base-RV footprints. Whole-circuit Monte Carlo remains as
the safety net for anything not analytically tractable.

EQ/NE comparators take an analytical path whenever both sides
have extractable Dirac mass-maps with disjoint random-leaf
footprints, resolving to a sum-product over the discrete masses;
the same shortcut also widens to `gate_arith` composites and to
Bernoulli mixtures whose continuous arm fully covers the
support, so equality checks against an outcome of a categorical
or a mixture resolve symbolically.

Symbolic prints in the simplifier use `std::to_chars`
shortest-roundtrip formatting, so folds like `2 * Exp(0.4)` now
print `exponential:0.2` instead of `0.20000000000000001`.

`provsql.simplify_on_load` (default `on`) runs the universal
peephole pass at load time, so every downstream consumer
(semiring evaluators, MC, `view_circuit`, PROV-XML export,
Studio) sees the simplified form.

### Conditional inference

The polymorphic moment dispatchers `expected` / `variance` /
`moment` / `central_moment` / `support` all accept an optional
`prov uuid DEFAULT gate_one()` argument; passing `provenance()`
from inside a tracked query conditions on the row's filter
event automatically. New companion C entry points
`rv_sample(token, n, prov)` (SRF over `float8`),
`rv_histogram(token, bins, prov)` (returning `jsonb`), and
`rv_analytical_curves(token, prov, n_points)` (SRF returning
`(x, pdf, cdf)` rows; mass-stems for discrete arms) expose
conditional samples, histograms, and closed-form PDF/CDF curves
for inspection and downstream analytics.

Closed-form truncated distributions cover Normal (Mills ratio),
Uniform (intersected support), Exponential (memorylessness on a
lower bound, finite-interval truncation via the lower incomplete
gamma), and Erlang (via the same regularised incomplete-gamma
machinery). The truncation pipeline also handles Bernoulli
mixtures (each arm truncated independently and the surviving mass
renormalised), categoricals (filtered outcomes plus rescaling),
and Diracs (kept or dropped against the conditioning event); a
universally-infeasible truncated subtree short-circuits to a
`NaN`-typed Dirac so downstream evaluators do not fire MC blindly.
On top of the moment fast paths, `rv_sample` and `rv_histogram`
take an inverse-CDF fast path on bare `gate_rv` conditional
events – Uniform / Exponential by memoryless inverse, Normal by
Beasley-Springer-Moro – bypassing MC entirely when the gate is a
single recognised distribution under a closed-form truncation.
Anything outside the closed-form table falls back to MC
rejection sampling at `provsql.rv_mc_samples`; a `NOTICE` (or,
for histograms / moments, an error) fires when fewer than the
requested `n` samples land within the budget.

### Aggregation over random variables

Three RV-returning aggregates: `sum`, `avg`, `product`
(over `random_variable`). They lower to a single `gate_arith`
root over per-row `gate_mixture` children produced by the new
`rv_aggregate_semimod` helper. `aggtype`-based dispatch lets the
planner-hook recognise RV-returning aggregates and wrap the
per-row argument before the SFUNC sees it; the FFUNC pulls the
provenance back out of each mixture's first child to build the
matching denominator (`AVG`) or to patch the multiplicative
identity into the else-branch (`PRODUCT`). The
`INITCOND = '{}'` convention lets each aggregate define its own
empty-group identity (`as_random(0)` for `SUM`, SQL `NULL` for
`AVG`, `as_random(1)` for `PRODUCT`).

`HAVING` clauses whose outcome collapses to a deterministic
scalar are supported natively, including the natural shape
`HAVING expected(avg(rv)) > 20` (and the analogous
`variance` / `moment` / `central_moment` over an RV
aggregate). The planner skips the HAVING-lift on such quals
and lets PostgreSQL filter the surviving groups directly, while
the per-group `gate_delta` wrapper is still emitted so the
provenance shape is unchanged. Quals that compute on
`agg_token` results (the historical HAVING surface) continue
to route through `having_Expr_to_provenance_cmp`.

### Studio companion release

ProvSQL Studio 1.1.0 ships in parallel on PyPI as
`provsql-studio==1.1.0`; minimum required extension version is
1.5.0. The new Studio features include the distribution-profile
panel (μ/σ², histogram, PDF/CDF toggle, wheel zoom) with a
closed-form analytical overlay drawn on top of the histogram
bars (terracotta SVG path for continuous arms, discs-on-stems
for Bernoulli mixtures / categoricals / Diracs, staircase
overlay in CDF mode), the `Sample` evaluator with conditional-MC
budget hints, the `Condition on` row-prov auto-preset,
simplified-circuit rendering driven by `provsql.simplify_on_load`,
Config-panel rows for `monte_carlo_seed`, `rv_mc_samples`,
`simplify_on_load`, and a footer that surfaces both the
extension and the Studio package versions (plus a new
`--version` CLI flag). See Studio release notes for details.

### Internal

- Unified `migrate_probabilistic_quals` classifier in
  `src/provsql.c` replaces the historical pair
  `migrate_aggtoken_quals_to_having` + `extract_rv_cmps_from_quals`;
  routes every qual through a `qual_class` enum (pure-RV,
  pure-agg, deterministic, plus mixed-error classes).
- `gate_agg` arm in `monteCarloRV::evalScalar` unlocks HAVING+RV
  under Monte Carlo.
- `gate_delta` is transparent to the rv_* event walker in
  `Sampler::evalBool` and `walkAndConjunctIntervals` so the
  δ-semiring algebra and the random-variable algebra compose
  cleanly.
- `getJointCircuit` in `MMappedCircuit.cpp` builds a multi-rooted
  BFS so shared `gate_rv` leaves between `input` and `prov` are
  loaded into a single `GenericCircuit` and consequently couple
  correctly under MC rejection sampling.
- `random_variable` is now a thin wrapper over `pg_uuid_t` with
  bare-UUID text I/O and a binary-coercible `WITHOUT FUNCTION`
  cast to / from `uuid`; the planner hook emits a `RelabelType`
  instead of a `FuncExpr`. The historical cached-scalar field
  has been removed.
- `runConstantFold` in the load-time simplifier pass folds any
  deterministic `gate_arith` subtree to a single `gate_value`
  (so e.g. `arith(NEG, value:c)` collapses to `value:-c` before
  `asRvVsConstCmp` looks at the cmp).
- `matchTruncatedSingleRv` (in `RangeCheck.h`) factors the
  closed-form single-RV shape detection used by
  `try_truncated_closed_form` / `try_truncated_closed_form_sample`
  / `rv_analytical_curves`, keeping the supported-shape set in
  sync across moments, sampling, and PDF/CDF curves.
- `HybridEvaluator::double_to_text` uses `std::to_chars` for
  shortest-roundtrip formatting of folded scalar coefficients.

### Bug fixes

- Backend segfault at `verbose_level >= 20` when deparsing an
  `EXCEPT`-rewritten tree. `transform_except_into_join` was
  leaving the synthesised `RTE_JOIN` with `NULL` `eref` /
  `joinaliasvars` / `joinleftcols` / `joinrightcols`; execution
  was fine (outer `Var`s reference the inputs directly) but the
  ruleutils deparser walks the rtable and crashed. All four
  fields are now populated on supported PostgreSQL versions
  (`joinleftcols` / `joinrightcols` / `joinmergedcols` are
  guarded for PG &lt; 13). New regression `verbose_setops`
  covers `EXCEPT` and non-`ALL` `UNION`.
- `READM` / `READB` in `provsql_mmap.c` now compare `read()`
  against `(ssize_t)sizeof(...)` so the size check no longer
  promotes to unsigned and masks short-read errors. File-local
  globals are marked `static` and the `-Wmissing-variable-declarations`
  / `-Wunused-result` warnings are clean.
- Tree-mutator / tree-walker callbacks in `src/provsql.c` now
  take `void *` (PostgreSQL's idiom) so clang's
  `-Wcast-function-type-strict` no longer fires at every
  `expression_tree_mutator` / `expression_tree_walker`
  call site; the dead `collect_rv_footprint` helper in
  `HybridEvaluator.cpp` is dropped (its job is done by
  `FootprintCache` in `Expectation.cpp`) and a bare `move()`
  in `where_provenance.cpp` is qualified as `std::move()`.
  Both gcc and clang now build clean.

### GUCs (user-facing)

- `provsql.monte_carlo_seed` (default `-1`): pinning seeds the
  MC sampler for reproducibility across runs and across the
  Bernoulli and continuous sampling paths.
- `provsql.rv_mc_samples` (default `10000`): sample budget for
  the analytical-evaluator MC fallback. Set to `0` to require
  analytical answers (the fallback then raises).
- `provsql.simplify_on_load` (default `on`): runs the universal
  peephole simplifier when circuits are loaded into memory.

`provsql.hybrid_evaluation` is debug-only (`GUC_NO_SHOW_ALL`);
end users have no reason to flip it.

### New documentation

- `doc/source/user/continuous-distributions.rst`: full user
  surface.
- `doc/source/user/casestudy6.rst`: *The City Air-Quality Sensor
  Network*, the first Studio-driven case study.
- `doc/source/dev/continuous-distributions.rst`: architecture
  companion.

### ABI / compatibility

- `gate_type` enum extended (`gate_rv`, `gate_arith`,
  `gate_mixture` appended; no renumbering).
- mmap format compatible with 1.4.0.
- `random_variable` text I/O is bare UUID; the type is binary-
  coercible with `uuid` (cast declared `WITHOUT FUNCTION`), so
  the on-disk and on-wire representations are identical to
  `uuid`. The struct is `pg_uuid_t`.
- `ALTER EXTENSION provsql UPDATE` is sufficient.

## [1.4.0] - 2026-05-09

Major release headlining the **ProvSQL Studio** companion (released
in parallel as `provsql-studio` 1.0.0 on PyPI) and a substantial
expansion of the compiled-semiring family.  The mmap circuit format
is unchanged from 1.3.0; an `ALTER EXTENSION provsql UPDATE` is
enough.

### ProvSQL Studio companion release

[**ProvSQL Studio**](https://provsql.org/docs/user/studio.html), a
self-contained Flask/JS web UI for provenance inspection, ships in
parallel as `pip install provsql-studio==1.0.0`.  Studio renders the
provenance DAG behind any UUID or `agg_token` cell, runs any
compiled semiring (or probability method or PROV-XML export) against
a pinned node, lights up the source rows of a Where-mode result via
hover, and prefils `add_provenance` / `create_provenance_mapping`
calls from the schema panel.  Studio's version stream is independent
of the extension's; the
[compatibility matrix](https://provsql.org/docs/user/studio.html#compatibility)
in the user guide records each Studio release's minimum required
extension version (1.0.0 ↔ extension 1.4.0+).  The Docker image
`inriavalda/provsql:1.4.0` bundles both, exposes Studio on port 8000,
and replaces the legacy Apache + `where_panel` PHP UI.

### New compiled semirings

Ten new `sr_*` evaluators land alongside the existing
`sr_formula` / `sr_counting` / `sr_why` / `sr_boolexpr` /
`sr_boolean` family.  All are dispatched through the
`provenance_evaluate_compiled` C++ path, so they evaluate in a
single circuit traversal and respect circuit caching.

- **`sr_how(token, mapping)`**: canonical `N[X]` polynomial
  provenance (how-provenance), the universal commutative-semiring
  carrier.

- **`sr_which(token, mapping)`**: which-provenance / lineage: the
  set of input labels that influence the result.

- **`sr_tropical(token, mapping)`**: tropical (min-plus) semiring
  on `float8`, returning the cost of the cheapest derivation.

- **`sr_viterbi(token, mapping)`**: Viterbi (max-times) semiring
  on `float8` `∈ [0, 1]`, returning the probability of the most
  likely derivation.

- **`sr_lukasiewicz(token, mapping)`**: Łukasiewicz fuzzy
  semiring: `+ = max`, `× = max(a + b − 1, 0)` on `float8`
  `∈ [0, 1]`, preserving crisp truth and avoiding the near-zero
  collapse of long product chains.

- **`sr_minmax(token, mapping, element_one)`** and
  **`sr_maxmin(token, mapping, element_one)`**: min-max / max-min
  m-semirings over a user-defined enum carrier (security-classification
  shape and trust/availability shape, respectively).  The third
  argument is a sample value of the carrier enum, used only for type
  inference.

- **PG14+: `sr_temporal(token, mapping)`,
  `sr_interval_num(token, mapping)`,
  `sr_interval_int(token, mapping)`**: interval-union m-semiring
  carriers over `tstzmultirange`,
  `nummultirange`, and `int4multirange`.  `sr_temporal` subsumes
  the old `union_tstzintervals_*` helpers (state functions,
  aggregates, monus) which have been removed; the user-facing
  `union_tstzintervals(token, mapping)` wrapper is now a thin
  `SELECT sr_temporal(...)` call retained for backward compatibility,
  and `timetravel`, `timeslice`, `history`, and `get_valid_time` now
  call `sr_temporal` directly.

- **`sr_boolexpr` signature change**: the provenance-mapping
  argument is now optional (`token2value regclass = NULL`).  When
  omitted, leaves are rendered as bare `x<id>` placeholders.
  Existing one-argument callers continue to work unchanged.

- **Paren elision in `sr_boolexpr` and `sr_formula` output**:
  redundant outer parentheses, parentheses around single-child
  subtrees, and parentheses around same-op nested subtrees are
  dropped at rendering time, so long expressions stay readable.
  The parsed expression is unchanged; only the textual form is
  shorter.  Callers that grep `sr_boolexpr` output for exact
  paren counts will need to adjust.

### Circuit introspection helpers

Two new SQL-level helpers expose the gate DAG so external tools can
walk a bounded slice without copying the entire circuit; Studio
uses them to render Circuit mode:

- **`circuit_subgraph(root UUID, max_depth INT DEFAULT 8)`**:
  returns `(node, parent, child_pos, gate_type, info1, info2, depth)`
  for the BFS-bounded subgraph rooted at `root`, joining
  `get_gate_type` / `get_children` / `get_infos` in a single
  recursive CTE and keeping every distinct DAG edge (a child reached
  from `k` parents within the bound contributes `k` rows; self-joins
  contribute one row per child position).

- **`resolve_input(uuid UUID)`**: returns
  `(relation regclass, row_data jsonb)` for the source row whose
  `provsql` column equals `uuid`, by enumerating every
  provenance-tracked relation.  Returns zero rows for non-input gates
  (`plus`, `times`, `agg`…).

### `agg_token` rendering and the `aggtoken_text_as_uuid` GUC

`agg_token` cells now have two render modes, controlled by a new
`provsql.aggtoken_text_as_uuid` GUC:

- **Off (default, unchanged)**: cells render as `value (*)`.

- **On (typical for UI layers like Studio)**: cells render as the
  underlying UUID, so callers can click through to the provenance
  circuit; the `value (*)` side is recovered via the new
  `agg_token_value_text(uuid)` helper, which returns
  `get_extra(token) || ' (*)'` when `token` resolves to an `agg`
  gate.

`agg_token_out` is consequently `STABLE` rather than `IMMUTABLE`
(the chosen output now depends on a session GUC).

### `provsql.tool_search_path` and external-tool robustness

A new `provsql.tool_search_path` GUC (colon-separated directories
prepended to `PATH` when invoking external tools) replaces the
previous "tool must be on the postmaster's `PATH`" assumption.  The
external-tool dispatch layer also gains:

- **Pre-flight tool lookup with structured error decoding**: calls
  fail fast with a clear message when a required tool is missing,
  instead of waiting for an opaque downstream error.

- **`statement_timeout` translation**: a `statement_timeout` that
  fires during d4 / c2d / dsharp / weightmc compilation now becomes
  a proper SQLSTATE 57014 (`query_canceled`) cancel rather than a
  raw subprocess kill.

- **SIGINT translation**: Ctrl-C during `find_external_tool`
  pre-flight is translated into a proper PostgreSQL cancel.

- **Private mkdtemp dir**: external tools now run in a per-call
  `mkdtemp` directory, closing a `/tmp` race on shared hosts.

### Bug fixes

- **`provenance_aggregate` UUID collision under concurrent
  aggregation.** `SUM(id)` and `AVG(id)` over the same children
  could collapse to a single agg gate, after which their
  concurrent `set_infos` calls would overwrite each other's
  aggregation operator (and `provsql_having` would read the wrong
  `agg_kind` under cross-backend contention).  The aggregate
  function OID is now folded into the gate UUID so the two queries
  produce distinct gates.

- **`CircuitCache` poisoning under concurrent gate creation.** A
  rare lost-write between two backends creating the same gate
  could leave the cache pointing at the wrong type / children
  pair.  Fixed; the cache's return-value contract is now aligned
  with what the callers expect (`src/CircuitCache.cpp`).

- **`CircuitCache` poisoning when calling `get_gate_type` before
  `get_children`.** A separate cache-coherence bug along the
  `get_gate_type` → `get_children` ordering has been fixed.

- **Where-provenance column position for multi-table joins.**
  PROJECT-gate column positions were computed against the wrong
  RTE for multi-table joins, causing empty locator sets on some
  query shapes.  Fixed.

- **1.2.3 → 1.3.0 upgrade WARNING text.** The recovery-instructions
  block raised by the storage-layout check used `%s` placeholders
  inside a `RAISE WARNING`, where the substitution marker is `%`
  (no type letter); the data-directory path was rendered with a
  stray `s` appended (`<datadir>s` instead of `<datadir>`). Fixed.
  The behaviour of the upgrade itself was unaffected.

### Documentation

- **Studio user-guide chapter** (`doc/source/user/studio.rst`): a
  full walkthrough of Where mode, Circuit mode, the eval strip, and
  the Config panel, plus a compatibility matrix and screenshots.
  Cross-links from the introduction, semiring, and probability
  pages.

- **Semirings chapter expansion**
  (`doc/source/user/semirings.rst`, +300 lines): new sections
  documenting `sr_how`, `sr_which`, `sr_tropical`, `sr_viterbi`,
  `sr_lukasiewicz`, `sr_minmax` / `sr_maxmin`, and the PG14+
  interval-union family, with a capability matrix summarising
  each semiring's identities and δ-handling.

- **Expanded case studies**: Case Study 1 gains a
  *Minimum Security Clearance* step that walks `sr_minmax` over a
  `classification_level` enum mapping; case study 4 has its
  temporal-DB code samples migrated from `union_tstzintervals` to
  `sr_temporal`; case studies 3 and 5 are realigned with the new
  paren-elided `sr_boolexpr` / `sr_formula` output.

- **Developer guide**: new Studio architecture chapter
  (`doc/source/dev/studio.rst`) covering the Flask app layout, the
  `/api/*` surface, the auto-prepare and `search_path` pinning
  strategy, and how Circuit mode walks `circuit_subgraph`.

- **Build-system chapter**: new "Studio releases" section in
  `doc/source/dev/build-system.rst` documenting Studio's
  independent version stream, Trusted Publishing on PyPI, the
  `studio-v*` tag workflow, and the hand-edited
  `studio/CHANGELOG.md` discipline.

### Infrastructure

- **Studio CI workflow** (`.github/workflows/studio.yml`): Python
  3.10 / 3.11 / 3.12 / 3.13 × PostgreSQL 14 / 15 / 16 matrix
  covering pytest, Playwright e2e, ruff, and a wheel-install smoke.

- **Studio release pipeline**
  (`.github/workflows/studio-release.yml`): tag-triggered
  (`studio-v*`), publishes to PyPI via Trusted Publishing,
  attaches sdist + wheel to a GitHub release, embeds
  the matching `studio/CHANGELOG.md` section in the release notes,
  and aborts loudly if the section is missing.

- **Docker image rework**: bundles Studio (PyPI install at image
  build time, contributor `STUDIO_SOURCE=` override for editable
  installs); adds the PGDG apt source so any `PSQL_VERSION` resolves
  (Debian bookworm only ships 15); collapses the apt layer; replaces
  Apache + `where_panel/` with `provsql-studio` on port 8000;
  parallelises `make` in the build.

- **`where_panel/` removed.**  The legacy PHP where-provenance UI is
  superseded by Studio's Where mode.

### Upgrade procedure

```sh
make install
```

In each database that uses ProvSQL:

```sql
ALTER EXTENSION provsql UPDATE;
```

The mmap circuit format is unchanged from 1.3.0; for users already
on 1.3.x no migration is required.  Users still on 1.2.x must run
`provsql_migrate_mmap` first to move the flat
`$PGDATA/provsql_*.mmap` files into the per-database layout
introduced in 1.3.0; see the [1.3.0 release notes](https://provsql.org/releases/v1.3.0/)
for the full procedure.

## [1.3.1] - 2026-05-04

A bug-fix release focused on `repair_key` / `mulinput` correctness,
plus a corrected upgrade path from 1.2.3 and documentation additions
(a fifth case study and expanded material in case studies 1 and 2).
No on-disk format change relative to 1.3.0; an
`ALTER EXTENSION provsql UPDATE` is enough.

### Upgrade-script corrections

- **`sql/upgrades/provsql--1.2.3--1.3.0.sql`** shipped with 1.3.0 only
  carried the per-database mmap migration warning and missed two
  groups of SQL-surface changes that had landed in
  `provsql.common.sql` / `provsql.14.sql` during the 1.3.0 dev cycle:
  the lazy-input-gate refactor of `add_provenance` / `repair_key`
  (commit `f670b7f`) and the schema-qualified
  `provsql.time_validity_view` references in `timetravel`,
  `timeslice`, `history`, and `get_valid_time` (commit `1f59032`).
  Users on 1.2.3 who ran `ALTER EXTENSION provsql UPDATE TO '1.3.0'`
  ended up with a stale set of function bodies. The script in 1.3.1
  has been corrected and now applies all the missing changes; users
  still on 1.2.3 reach a clean 1.3.0-equivalent SQL surface when they
  upgrade after 1.3.1.

- **`sql/upgrades/provsql--1.3.0--1.3.1.sql`** applies the same
  catch-up changes on the 1.3.0 → 1.3.1 path so that users **already
  on 1.3.0** (who came through the broken upgrade) are brought back
  in sync. Fresh installs of 1.3.0 also run this script, but the
  CREATE OR REPLACE statements match the source already on disk, so
  it is a no-op for them.

### Bug fixes

- **`probability_evaluate(..., 'tree-decomposition')` on circuits
  containing `mulinput` gates.** Input gates produced by `repair_key`
  could share an internal id when their UUIDs were never materialised
  in the d-DNNF builder, causing the probability to be wrong and to
  vary from one session to the next on identical data. The aliasing
  has been removed (`src/BooleanCircuit.cpp`,
  `src/dDNNFTreeDecompositionBuilder.cpp`); a regression test
  (`test/sql/treedec_mulinput.sql`) covers the affected query shapes.

- **Off-by-one in `BooleanCircuit::rewriteMultivaluedGates`.** The
  splitter that turns a `mulinput` into a chain of independent
  Bernoulli inputs produced non-deterministic probabilities under
  self-join + `GROUP BY` queries. Fixed; the four built-in evaluation
  methods (default, `'possible-worlds'`, `'tree-decomposition'`,
  `'monte-carlo'`) now agree on `mulinput`-bearing circuits.

- **Shapley and Banzhaf computation on `mulinput` circuits.**
  `shapley()`, `shapley_all_vars()`, `banzhaf()`, and
  `banzhaf_all_vars()` previously walked through `mulinput` gates and
  returned meaningless values. They now raise a clear error
  identifying the unsupported gate type.

### Documentation

- **New Case Study 5: The Wildlife Photo Archive.** A 30-photo /
  13-species / 63-detection synthetic dataset demonstrates the
  `VALUES` clause, `repair_key` and the `mulinput` gate (with the
  numerical effect of mutual exclusion made explicit via
  `sr_boolexpr` and `probability_evaluate`), probabilistic ranking
  versus naive confidence thresholding, `EXCEPT` with monus, common
  table expressions, and `expected()` aggregates. The case study is
  bundled (no external data download) and is part of the regression
  suite.

- **Case Study 1** gains three steps in the circuit-inspection
  section: a tree-decomposition probability variant in the benchmark
  step, an `sr_boolexpr` step on the Nairobi monus token, and a
  programmatic circuit-inspection step using `get_nb_gates`,
  `get_gate_type`, `get_children`, and `identify_token`.

- **Case Study 2** gains two steps: a bulk Shapley/Banzhaf step using
  `shapley_all_vars` / `banzhaf_all_vars` (contrasted with the
  per-variable cross-join from the existing Steps 13 and 14), and a
  step on arithmetic over aggregate results illustrating the
  `agg_token` cast warning.

- **Copy-to-clipboard buttons** on every documentation code block
  (`sphinx-copybutton`). A small JS shim
  (`doc/source/_static/copybutton-shim.js`) papers over an
  incompatibility between `sphinx-copybutton` 0.4.0 (the version in
  Ubuntu Noble's apt) and Sphinx 9.

### Infrastructure

- Release tarballs and CI workflows exclude the `studio/`
  subdirectory for future developments.

### Upgrade procedure

```sh
make install
```

In each database that uses ProvSQL:

```sql
ALTER EXTENSION provsql UPDATE;
```

The mmap circuit format is unchanged from 1.3.0; no migration is
required.

## [1.3.0] - 2026-05-04

### Breaking change: per-database circuit storage

Prior to 1.3.0, the provenance circuit was stored in four flat files at
the root of the PostgreSQL data directory (`$PGDATA/provsql_gates.mmap`,
`provsql_wires.mmap`, `provsql_mapping.mmap`, `provsql_extra.mmap`),
shared across all databases in the cluster. Starting with 1.3.0, each
database gets its own isolated set of files under
`$PGDATA/base/<db_oid>/`.

**Users upgrading from 1.2.x must migrate their circuit data before
upgrading.** The new `provsql_migrate_mmap` tool handles this. If the
migration is skipped, existing circuit data becomes inaccessible (new
provenance queries still work, but provenance computed under the old
version is lost). The upgrade script detects old flat files and raises a
WARNING with recovery instructions if they are still present.

#### Upgrade procedure

1. Install the new ProvSQL binaries:
   ```
   make install
   ```

2. Run the migration tool as the `postgres` user:
   ```
   provsql_migrate_mmap -D $PGDATA -c <connstr>
   ```
   The tool reads the old flat files, collects root UUIDs from each
   database's provenance-tracked tables, writes per-database files under
   `$PGDATA/base/<db_oid>/`, and deletes the old flat files on success.

3. Restart PostgreSQL.

4. In each database that uses ProvSQL:
   ```sql
   ALTER EXTENSION provsql UPDATE;
   ```

#### If you forgot step 2

If PostgreSQL has already been restarted with the new binaries before
migrating, some empty per-database files may have been created. To
recover:

1. Delete the empty per-database files:
   ```
   rm -f $PGDATA/base/*/provsql_*.mmap
   ```
2. Restart PostgreSQL.
3. Immediately run `provsql_migrate_mmap` before executing any
   provenance query.

### Lazy input gate creation

`add_provenance()` no longer eagerly writes an input gate to the circuit
for every existing row in the table at the time it is called. Gates are
now created on first reference during a query, at the cost of a small
overhead on the first query that touches each row. This significantly
reduces the overhead of provisioning large tables.

### Four case studies

Four worked examples have been added to the documentation and are
included as regression tests:

- **Case Study 1: The Intelligence Agency**: simple introductory
  example with Boolean and why-provenance.
- **Case Study 2: The Open Science Database**: comprehensive example
  covering why-provenance, where-provenance, custom semirings,
  probabilities, Shapley and Banzhaf values.
- **Case Study 3: Île-de-France Public Transit**: Boolean provenance
  and formula inspection over GTFS transit data.
- **Case Study 4: Government Ministers Over Time**: temporal provenance
  with `union_tstzintervals` and time-validity views.

### Bug fixes

- Fix GROUP BY provenance aggregation silently dropped when ORDER BY
  referenced the semiring result column.
- Fix d-DNNF tree decomposition: deduplicate OR gate children to prevent
  double-counting in probability evaluation.
- Fix NULL dereference and out-of-bounds crashes in where-provenance on
  views.
- Fix temporal functions (`time_filter`, `time_range`, `in_interval`) to
  use schema-qualified `provsql.time_validity_view`, preventing failures
  when `search_path` does not include the `provsql` schema.
- Fix `sr_boolean` evaluation when the provenance mapping uses integer
  values.
- Fix where-provenance PROJECT gate positions for provenance tables that
  are not the first RTE in a query, causing empty locator sets on some
  PostgreSQL versions.

## [1.2.3] - 2026-04-12

### PGXN improvements

- Prevent indexing of secondary documentation directories
  (`doc/source/`, `doc/tutorial/`, `doc/demo/`, `doc/aggregation/`,
  `doc/temporal_demo/`, `where_panel/`) on the PGXN distribution page
  via `no_index` in `META.json`.

- Document PGXN as an installation channel in the user guide, with
  a note that `pgxn install` does not configure
  `shared_preload_libraries`.

- Add a GitHub Actions workflow (`.github/workflows/pgxn.yml`) that
  automatically publishes releases to PGXN on version-tag pushes.

### Documentation and repository housekeeping

- Add `CODE_OF_CONDUCT.md`.

- Add architecture dataflow diagram to the website overview page.

- Replace `sudo` with generic "as a user with write access to the
  PostgreSQL directories" wording across installation and contribution
  documentation.

## [1.2.2] - 2026-04-11

### In-place extension upgrades

`ALTER EXTENSION provsql UPDATE` is now supported, starting with this
release.  A committed chain of upgrade scripts under `sql/upgrades/`
covers every previous release (1.0.0 → 1.1.0 → 1.2.0 → 1.2.1 → 1.2.2),
so users on any historical version can upgrade in place without
dropping and recreating the extension.  The persistent provenance
circuit (memory-mapped files) is preserved across the upgrade: the
on-disk format has been binary-stable since 1.0.0, and the relevant
headers (`src/MMappedCircuit.h`, `src/provsql_utils.h`) now carry
explicit warnings so future contributors don't break that guarantee
by accident.

A pg_regress regression test (`test/sql/extension_upgrade.sql`)
exercises the full chain end-to-end on every PostgreSQL version in
the CI matrix, installing the extension at 1.0.0 from a frozen
install-script fixture and walking it up to the current
`default_version`.  See the new "Extension Upgrades" section of the
developer guide for the workflow contributors should follow when
making SQL changes.

### Repository housekeeping and discoverability

- **`CHANGELOG.md`** at the repository root, mirroring the release
  notes published at
  [provsql.org/releases](https://provsql.org/releases/).  It is
  automatically kept in sync by `release.sh`.

- **GitHub issue and pull-request templates** under `.github/`.
  The bug-report form prompts for PostgreSQL version, ProvSQL
  version, OS, a minimal SQL reproducer, and optional verbose-mode
  output; the PR template carries a contributor checklist and links
  to the developer guide.

- **DockerHub** image-version badge added to the README
  ([`inriavalda/provsql`](https://hub.docker.com/r/inriavalda/provsql))
  and a prose pointer on the website overview page.

- **PGXN `META.json`** at the repository root, making ProvSQL ready
  for submission to the [PostgreSQL Extension Network](https://pgxn.org).
  Submission will happen once upstream approval lands; no change to
  the build or install flow in the meantime.

- **`CITATION.cff`** now carries the Zenodo concept DOI
  ([`10.5281/zenodo.19512786`](https://doi.org/10.5281/zenodo.19512786))
  and a Software Heritage archive URL in its `identifiers` block.

### Infrastructure

- `release.sh` learned to update `CITATION.cff`, `CHANGELOG.md`, and
  `META.json` in sync with `provsql.common.control` and
  `website/_data/releases.yml`, and to enforce the presence of an
  upgrade script (auto-generating a no-op when no SQL sources have
  changed since the previous tag).
- CI workflows now fetch git tags so `git describe` works inside
  the pgxn-tools containers, which unblocks the Makefile's
  dev-cycle upgrade-script generation.
- The four build / docs workflows' `paths-ignore` lists exclude
  `META.json`, `.github/ISSUE_TEMPLATE/**`, and
  `.github/pull_request_template.md`, so metadata-only edits do not
  trigger the full CI matrix any more.

### No SQL-level changes

There are **no changes to `sql/provsql.common.sql` or
`sql/provsql.14.sql`** in this release.  The SQL API, query
rewriter, semiring evaluators, and probability machinery are
unchanged from 1.2.1.  The upgrade script `1.2.1 → 1.2.2` is
accordingly an empty placeholder.

## [1.2.1] - 2026-04-11

Maintenance release headlining the new **developer guide** and laying
the groundwork for long-term archival and citation.

### Highlights

- **Developer guide** (14 chapters, ~3500 lines): PostgreSQL extension
  primer, architecture, query rewriting pipeline, memory management,
  where-provenance, data-modification tracking, aggregation semantics,
  semiring and probability evaluation (including the block-independent
  database model and the expected Shapley / Banzhaf algorithm from
  Karmakar et al., PODS 2024), coding conventions, testing, debugging,
  and the build system.  Cross-references to Lean 4 machine-checked
  proofs of the positive-fragment rewriting rules and the m-semiring
  axioms.  See the new Developer Guide tab in the documentation.

- **User guide updates**: expanded coverage of `expected()`, the
  `choose` aggregate, custom semiring evaluation, and diagnostic
  functions.  "Formula semiring" has been renamed to "symbolic
  representation" throughout.

- **`CITATION.cff`**: standard citation metadata at the repo root.
  GitHub now shows a **Cite this repository** button that emits
  BibTeX and APA for the ICDE 2026 paper.

- **Software Heritage** archival is active – the full repository
  history is continuously preserved at archive.softwareheritage.org.

- **Zenodo integration** enabled: starting with this release, every
  tagged version receives a persistent DOI
  ([10.5281/zenodo.19512786](https://doi.org/10.5281/zenodo.19512786)).

### Fixes

- `create_provenance_mapping_view` is now available on all supported
  PostgreSQL versions, not only PG 14+.

- External-tool tests (`c2d`, `d4`, `dsharp`, `minic2d`, `weightmc`,
  `view_circuit_multiple`) now skip cleanly when the tool is not
  installed, instead of being removed from the test schedule.

### Infrastructure

- Automated documentation coherence check runs in CI (validates every
  `:sqlfunc:` / `:cfunc:` / `:cfile:` / `:sqlfile:` reference resolves
  to a live Doxygen anchor).
- Mobile-friendly Doxygen and Sphinx output.
- CI speedups: concurrency groups, skip-on-tags, macOS `pg_isready`
  race fix.
- In-place extension upgrades via `ALTER EXTENSION provsql UPDATE` are
  supported starting with this release; upgrade scripts live under
  `sql/upgrades/` and the path is exercised by an automated CI test.

## [1.2.0] - 2026-04-10

This release focuses on providing broader and more consistent support
for SQL language features within provenance tracking.  Systematic
testing across a wide range of query patterns led to numerous bug
fixes, new feature support, and clearer error messages for unsupported
constructs.

### New Features

- **CTE support**: Non-recursive `WITH` clauses now fully track
  provenance.  Nested CTEs (CTE referencing another CTE) and CTEs
  inside `UNION`/`EXCEPT` branches are supported.  Recursive CTEs
  produce a clear error message.

- **`INSERT ... SELECT` provenance propagation**: When both source
  and target tables are provenance-tracked, `INSERT ... SELECT` now
  propagates source provenance to the inserted rows instead of
  assigning fresh tokens.  A warning is emitted when the target table
  lacks a `provsql` column.

- **Correct arithmetic and expressions on aggregate results from
  subqueries**: Explicit casts (`cnt::numeric`), arithmetic
  (`cnt + 1`), window functions (`SUM(cnt) OVER()`), and expressions
  (`COALESCE`, `GREATEST`, etc.) on aggregate results from subqueries
  now produce correct values with a warning, using the original
  aggregate return type from the provenance circuit.

- **UNION ALL with aggregate columns**: `UNION ALL` of queries
  returning aggregate results now works correctly.

### Bug Fixes

- Fixed crash when mixing `COUNT(DISTINCT ...)` with `provenance()` or
  `sr_formula(provenance(), ...)` in the same query.

- Fixed `COUNT(*)` returning NULL instead of `0 (*)` on empty results
  without `GROUP BY`.

- Fixed `provenance_cmp` function failing with "function
  uuid_ns_provsql() does not exist" when `provsql` was not in
  `search_path`.

### Improved Error Messages

- `provenance_evaluate` on unsupported gate types now reports the
  specific gate type and suggests using compiled semirings.

- Subquery errors now read "Subqueries (EXISTS, IN, scalar subquery)
  not supported" instead of the misleading "Subqueries in WHERE
  clause".

- Clear error messages for unsupported operations on aggregate
  results: `DISTINCT` on aggregates, `UNION`/`EXCEPT` (non-ALL) with
  aggregates, `ORDER BY`/`GROUP BY` on aggregate results from
  subqueries.

- Dropped redundant "by provsql" suffix from all error messages (the
  "ProvSQL:" prefix is already present).

### Documentation

- Updated supported/unsupported SQL features list with accurate
  coverage based on systematic testing.

- Added documentation for `INSERT ... SELECT` provenance propagation.

- Expanded aggregation documentation with examples of casts, window
  functions, `COALESCE`, and `GREATEST` on aggregate results.

- Added workaround guidance for unsupported features (use `LATERAL`
  for correlated subqueries, explicit cast for comparison on
  aggregates).

## [1.1.0] - 2026-04-09

### Support for arithmetic on aggregate results

Queries performing arithmetic on aggregate results (e.g.,
`SELECT COUNT(*)+1` or `SUM(id)*10`) are now supported.  Previously,
these queries produced incorrect results because the planner hook
replaced aggregate references with `agg_token` values without
adjusting surrounding operator type expectations.  This is handled by
adding implicit and assignment casts from `agg_token` to standard SQL
types (`numeric`, `double precision`, `integer`, `bigint`, `text`),
and by inserting appropriate type casts during query rewriting when
aggregate results are used inside operators or functions.  A warning
is emitted when provenance information is lost during such
conversions.

### Infrastructure improvements

- Versioned Docker image tagging (images are now tagged with the
  release version in addition to `latest`).
- Improved release process: post-release version bump is now
  automated, and release tarballs exclude non-essential files (CI
  workflows, release script, branding, Docker, and website assets).
- CI fixes for macOS and documentation builds.

## [1.0.0] - 2026-04-05

Initial official release of ProvSQL after 10 years of development.
ProvSQL is now fully documented and usable in production.
