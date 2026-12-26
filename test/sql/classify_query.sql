\set ECHO none
\pset format unaligned

-- Exercises the query-time TID / BID / OPAQUE classifier surfaced
-- through the provsql.classify_top_level GUC.  When on, every
-- top-level SELECT that touches a relation emits a NOTICE of the
-- form
--
--    ProvSQL: query result is TID (sources: schema.t1, ...)
--    ProvSQL: query result is TID (no provenance-tracked sources)
--    ProvSQL: query result is BID (sources: schema.t1)
--    ProvSQL: query result is OPAQUE
--
-- TID and BID carry a complete source list ; OPAQUE deliberately
-- omits the parenthetical because when the shape gate trips the
-- source list would be partial and misleading (the rtable walk
-- only reaches syntactically visible RTEs, missing relations
-- referenced from inside e.g. a SubLink).
--
-- <KIND> is TID, BID, or OPAQUE under the existing
-- provsql_table_kind taxonomy.  Scope :
--
--  * Single-source : a flat fromlist of RangeTblRefs with no
--    kind-altering features (SubLinks, modifying CTEs, DISTINCT,
--    GROUP BY, HAVING, aggregates, window functions, SRFs in the
--    target list), one tracked relation reached either directly or
--    through any depth of RTE_SUBQUERY entries.  ORDER BY, and LIMIT,
--    OFFSET marked plain(), are transparent.
--  * UNION ALL : a fully-UNION-ALL tree of subquery legs, each
--    independently TID, over pairwise-disjoint relid sets, promotes
--    to TID with the cumulative source list.
--  * Zero tracked sources : trivially TID, empty source list.
--  * Everything else : OPAQUE.
--
-- The classifier is gated on the executor not being already entered,
-- so PL/pgSQL bodies the rewriter calls into (e.g. provenance_times)
-- do not produce spurious extra NOTICEs.
--
-- Each result-bearing query is captured into a TEMP table via the
-- standard CREATE TEMP TABLE AS / remove_provenance idiom so its
-- rows can be printed deterministically (the random input-gate
-- UUIDs that ProvSQL attaches to query results would otherwise
-- diff across runs).

-- Demo relations -----------------------------------------------------

-- TID (the default after add_provenance).
CREATE TABLE cq_tid (id int, label text);
INSERT INTO cq_tid VALUES (1, 'a'), (2, 'b'), (3, 'c');
SELECT add_provenance('cq_tid');

-- A second TID relation, used in the UNION ALL disjoint-source case.
CREATE TABLE cq_tid2 (n int, lbl text);
INSERT INTO cq_tid2 VALUES (10, 'x'), (20, 'y');
SELECT add_provenance('cq_tid2');

-- BID with a single-column block key.
CREATE TABLE cq_bid (k int, v text);
INSERT INTO cq_bid VALUES (1, 'x'), (1, 'y'), (2, 'z');
SELECT repair_key('cq_bid', 'k');

-- OPAQUE via the set_table_info escape hatch.
CREATE TABLE cq_opaque (id int);
INSERT INTO cq_opaque VALUES (10), (20);
SELECT add_provenance('cq_opaque');
SELECT set_table_info('cq_opaque'::regclass::oid, 'opaque');

-- A plain PostgreSQL table with no provenance tracking.
CREATE TABLE cq_plain (id int);
INSERT INTO cq_plain VALUES (100);

-- (0) GUC default is off : the CTAS source SELECT goes through the
--     planner hook, but the gate is closed so no NOTICE fires.
CREATE TEMP TABLE cq_off AS SELECT id FROM cq_tid;
SELECT remove_provenance('cq_off');
DROP TABLE cq_off;

-- Switch on for everything below.
SET provsql.classify_top_level = on;

-- (1) Single-source TID, identity projection.
CREATE TEMP TABLE cq_r1 AS SELECT id FROM cq_tid;
SELECT remove_provenance('cq_r1');
SELECT id FROM cq_r1 ORDER BY id;

-- (2) Single-source TID under projection and WHERE.
CREATE TEMP TABLE cq_r2 AS SELECT label FROM cq_tid WHERE id = 2;
SELECT remove_provenance('cq_r2');
SELECT label FROM cq_r2;

-- (3) Single-source BID under identity.
CREATE TEMP TABLE cq_r3 AS SELECT k, v FROM cq_bid;
SELECT remove_provenance('cq_r3');
SELECT k, v FROM cq_r3 ORDER BY k, v;

-- (4) Single-source OPAQUE : the recorded kind propagates.
CREATE TEMP TABLE cq_r4 AS SELECT id FROM cq_opaque;
SELECT remove_provenance('cq_r4');
SELECT id FROM cq_r4 ORDER BY id;

-- (5) Plain (un-tracked) base relation : deterministic result, hence
--     trivially TID, with an empty sources list.
CREATE TEMP TABLE cq_r5 AS SELECT id FROM cq_plain;
SELECT id FROM cq_r5 ORDER BY id;

-- (6) Join of two TID tables : initial scope cannot certify
--     independence yet, so the result is OPAQUE; the sources list
--     names both tracked relations.
CREATE TEMP TABLE cq_r6 AS
  SELECT a.id, b.k FROM cq_tid a, cq_bid b WHERE a.id = b.k;
SELECT remove_provenance('cq_r6');
SELECT id, k FROM cq_r6 ORDER BY id, k;

-- (7) Inline subquery over a TID base relation : the classifier
--     descends through RTE_SUBQUERY, finds cq_tid as the sole
--     tracked source, and propagates TID.
CREATE TEMP TABLE cq_r7 AS
  SELECT id FROM (SELECT id, label FROM cq_tid WHERE id < 3) s;
SELECT remove_provenance('cq_r7');
SELECT id FROM cq_r7 ORDER BY id;

-- (8) Inline subquery over a BID base relation : kind preserved
--     through descent.
CREATE TEMP TABLE cq_r8 AS
  SELECT k FROM (SELECT k, v FROM cq_bid) s;
SELECT remove_provenance('cq_r8');
SELECT k FROM cq_r8 ORDER BY k;

-- (9) Doubly-nested inline subqueries over a TID base relation :
--     recursion handles arbitrary depth.
CREATE TEMP TABLE cq_r9 AS
  SELECT id FROM (SELECT id FROM (SELECT * FROM cq_tid) s1) s2;
SELECT remove_provenance('cq_r9');
SELECT id FROM cq_r9 ORDER BY id;

-- (10) Inline subquery wrapping a two-source join : the inner
--      sources are both surfaced; the cumulative source count is
--      two, so the outer classifies as OPAQUE.
CREATE TEMP TABLE cq_r10 AS
  SELECT id, k FROM (
    SELECT a.id, b.k FROM cq_tid a, cq_bid b WHERE a.id = b.k
  ) s;
SELECT remove_provenance('cq_r10');
SELECT id, k FROM cq_r10 ORDER BY id, k;

-- (11) Outer joining an inline subquery with a base relation :
--      sources from both layers contribute, total > 1, OPAQUE.
CREATE TEMP TABLE cq_r11 AS
  SELECT s.id, b.k FROM (SELECT id FROM cq_tid) s, cq_bid b
  WHERE s.id = b.k;
SELECT remove_provenance('cq_r11');
SELECT id, k FROM cq_r11 ORDER BY id, k;

-- Transparent operators --------------------------------------------
-- ORDER BY, and LIMIT, OFFSET marked plain() (a truncation of the
-- actual result), do not change row lineages; the
-- classifier should look through them and inherit the source's
-- recorded kind.  (The result-printing queries below remove_provenance
-- on the materialised temp first, then SELECT plain rows -- no
-- aggregate -- so the verification step itself classifies as TID
-- with no tracked sources rather than producing extra spurious
-- NOTICEs.)

-- (12) TID under ORDER BY.
CREATE TEMP TABLE cq_r12 AS SELECT id FROM cq_tid ORDER BY id DESC;
SELECT remove_provenance('cq_r12');
SELECT id FROM cq_r12 ORDER BY id;

-- (13) TID under LIMIT plain().
CREATE TEMP TABLE cq_r13 AS SELECT id FROM cq_tid ORDER BY id LIMIT plain(2);
SELECT remove_provenance('cq_r13');
SELECT id FROM cq_r13 ORDER BY id;

-- (14) TID under OFFSET plain().
CREATE TEMP TABLE cq_r14 AS SELECT id FROM cq_tid ORDER BY id OFFSET plain(1);
SELECT remove_provenance('cq_r14');
SELECT id FROM cq_r14 ORDER BY id;

-- Lineage-altering operators ----------------------------------------
-- Each of these turns per-row lineage into a composite (an OR of
-- input atoms for DISTINCT / GROUP BY, a sum over a group for
-- aggregates, a per-row function of multiple inputs for window
-- functions and for ORDER BY ... LIMIT, an atom-sharing fan-out for
-- SRFs).  None of them
-- preserve the per-row independent-atom property TID demands, so
-- the classifier rejects them and reports OPAQUE while still
-- enumerating the visible tracked sources for diagnostics.

-- (14b) ORDER BY ... LIMIT without plain(): the rank filter, each
--       row's annotation reading the rows before it.  Only the
--       classification is shown: the rows kept depend on whether the
--       rewriter tracks the rank (PostgreSQL 11 and later).
CREATE TEMP TABLE cq_r14b AS SELECT id FROM cq_tid ORDER BY id LIMIT 2;
DROP TABLE cq_r14b;

-- (15) DISTINCT.
CREATE TEMP TABLE cq_r15 AS SELECT DISTINCT label FROM cq_tid;
SELECT remove_provenance('cq_r15');
SELECT label FROM cq_r15 ORDER BY label;

-- (16) GROUP BY (no aggregate body needed for the gate trip).
CREATE TEMP TABLE cq_r16 AS SELECT label FROM cq_tid GROUP BY label;
SELECT remove_provenance('cq_r16');
SELECT label FROM cq_r16 ORDER BY label;

-- (17) GROUP BY + HAVING + aggregate, all three features rolled
--      into one case to keep the test count tractable.
CREATE TEMP TABLE cq_r17 AS
  SELECT label, count(*) AS c FROM cq_tid GROUP BY label HAVING count(*) >= 1;
SELECT remove_provenance('cq_r17');
SELECT label, c FROM cq_r17 ORDER BY label;

-- (18) Window function in the target list.
CREATE TEMP TABLE cq_r18 AS
  SELECT id, ntile(2) OVER (ORDER BY id) AS rn FROM cq_tid;
SELECT remove_provenance('cq_r18');
SELECT id, rn FROM cq_r18 ORDER BY id;

-- (19) Set-returning function in the target list.
CREATE TEMP TABLE cq_r19 AS
  SELECT generate_series(1, 2) AS g FROM cq_tid;
SELECT remove_provenance('cq_r19');
SELECT g FROM cq_r19 ORDER BY g;

-- UNION ALL specialisation ------------------------------------------
-- A fully-UNION-ALL tree of TID legs over pairwise-disjoint relid
-- sets promotes to TID with the cumulative source list.  Anything
-- else (UNION DISTINCT, INTERSECT, EXCEPT, mixed leg kinds, or
-- overlapping leg sources) falls back to OPAQUE.  UNION ALL of
-- compatible BID legs is deliberately deferred.

-- (20) Disjoint TIDs : the union is TID with both sources listed.
CREATE TEMP TABLE cq_r20 AS
  SELECT id AS x FROM cq_tid UNION ALL SELECT n AS x FROM cq_tid2;
SELECT remove_provenance('cq_r20');
SELECT x FROM cq_r20 ORDER BY x;

-- (21) Same TID on both legs : the relid is shared between legs,
--      so the gate-level atoms are not disjoint -- OPAQUE.
CREATE TEMP TABLE cq_r21 AS
  SELECT id FROM cq_tid WHERE id = 1
  UNION ALL
  SELECT id FROM cq_tid WHERE id = 2;
SELECT remove_provenance('cq_r21');
SELECT id FROM cq_r21 ORDER BY id;

-- (22) UNION (DISTINCT, the default without ALL) : the implicit
--      duplicate-elimination introduces an OR over rows, so the
--      union is not TID.  OPAQUE.
CREATE TEMP TABLE cq_r22 AS
  SELECT id AS x FROM cq_tid UNION SELECT n AS x FROM cq_tid2;
SELECT remove_provenance('cq_r22');
SELECT x FROM cq_r22 ORDER BY x;

-- (INTERSECT is omitted here : ProvSQL's rewriter rejects it
-- ahead of the classifier with "Set operations other than UNION
-- and EXCEPT not supported", so the CTAS errors out and the test
-- output becomes noisy.  The classifier's INTERSECT path falls
-- through to OPAQUE, identical to UNION DISTINCT and EXCEPT above
-- and below.)

-- (23) EXCEPT : OPAQUE.
CREATE TEMP TABLE cq_r23 AS
  SELECT id AS x FROM cq_tid EXCEPT SELECT n AS x FROM cq_tid2;
SELECT remove_provenance('cq_r23');
SELECT x FROM cq_r23 ORDER BY x;

-- (24) Heterogeneous kinds (TID UNION ALL BID) : not promoted.
--      The current rule requires every leg to be TID ; BID legs
--      fall through to OPAQUE.
CREATE TEMP TABLE cq_r24 AS
  SELECT id AS x FROM cq_tid UNION ALL SELECT k AS x FROM cq_bid;
SELECT remove_provenance('cq_r24');
SELECT x FROM cq_r24 ORDER BY x;

-- (25) UNION ALL of a TID leg and a plain (untracked) leg : the
--      plain leg classifies as TID with no sources, so the union's
--      cumulative source set is {cq_tid}, kind TID.
CREATE TEMP TABLE cq_r25 AS
  SELECT id AS x FROM cq_tid UNION ALL SELECT id AS x FROM cq_plain;
SELECT remove_provenance('cq_r25');
SELECT x FROM cq_r25 ORDER BY x;

-- (26) Three-leg UNION ALL : TID + TID + plain over disjoint
--      tracked relids.  Tests that nested SetOperationStmt nodes
--      are flattened correctly.
CREATE TEMP TABLE cq_r26 AS
  SELECT id AS x FROM cq_tid
  UNION ALL
  SELECT n AS x FROM cq_tid2
  UNION ALL
  SELECT id AS x FROM cq_plain;
SELECT remove_provenance('cq_r26');
SELECT x FROM cq_r26 ORDER BY x;

-- (27) FROM-less SELECT : rtable is empty, so the classifier stays
--      silent (no NOTICE).
SELECT 1 + 1 AS two;

-- (28) GUC off again : no NOTICE.
SET provsql.classify_top_level = off;
CREATE TEMP TABLE cq_off2 AS SELECT id FROM cq_tid;
SELECT remove_provenance('cq_off2');
DROP TABLE cq_off2;

-- ---------------------------------------------------------------
-- Multi-source TID promotion (independent-TID join inference).
-- The classifier no longer collapses n_meta>=2 to OPAQUE: when
-- every tracked source is TID, the registered ancestor sets are
-- pairwise disjoint, and the join is on unique keys (so that no source
-- row is in several rows of the result), the result is promoted to TID
-- with the cumulative source list.
-- ---------------------------------------------------------------
ALTER TABLE cq_tid ADD PRIMARY KEY (id);
ALTER TABLE cq_tid2 ADD PRIMARY KEY (n);
SET provsql.classify_top_level = on;

-- (29) Two-atom TID join over disjoint base relations.  Was OPAQUE
--      before the multi-source promotion ; now TID.
CREATE TEMP TABLE cq_r29 AS
  SELECT a.id FROM cq_tid a, cq_tid2 b WHERE a.id = b.n;
SELECT remove_provenance('cq_r29');
SELECT id FROM cq_r29 ORDER BY id;

-- (30) Three-atom TID join over disjoint base relations.  Still
--      TID under the conservative promotion (pairwise-disjoint
--      ancestor sets).
CREATE TABLE cq_tid3 (k int PRIMARY KEY);
INSERT INTO cq_tid3 VALUES (1), (2);
SELECT add_provenance('cq_tid3');
CREATE TEMP TABLE cq_r30 AS
  SELECT a.id
    FROM cq_tid a, cq_tid2 b, cq_tid3 c
   WHERE a.id = b.n AND a.id = c.k;
SELECT remove_provenance('cq_r30');
SELECT id FROM cq_r30 ORDER BY id;

-- (31) TID + BID is NOT promoted : every source must be TID.  Stays
--      OPAQUE.
CREATE TEMP TABLE cq_r31 AS
  SELECT a.id FROM cq_tid a, cq_bid b WHERE a.id = b.k;
SELECT remove_provenance('cq_r31');
SELECT id FROM cq_r31 ORDER BY id;

-- (32) Two derived TIDs with disjoint ancestry : ancestor sets
--      {cq_tid} and {cq_tid2} are disjoint, so promoted to TID.
CREATE TABLE cq_derived_a AS
  SELECT id, provsql FROM cq_tid;
CREATE TABLE cq_derived_b AS
  SELECT n AS id, provsql FROM cq_tid2;
ALTER TABLE cq_derived_a ADD PRIMARY KEY (id);
ALTER TABLE cq_derived_b ADD PRIMARY KEY (id);
CREATE TEMP TABLE cq_r32 AS
  SELECT a.id FROM cq_derived_a a, cq_derived_b b WHERE a.id = b.id;
SELECT remove_provenance('cq_r32');
SELECT id FROM cq_r32 ORDER BY id;

-- (33) Derived TID joined with one of its source tables : ancestor
--      sets overlap on cq_tid, so the conservative gate refuses
--      promotion and the result is OPAQUE.
CREATE TEMP TABLE cq_r33 AS
  SELECT a.id FROM cq_derived_a a, cq_tid b WHERE a.id = b.id;
SELECT remove_provenance('cq_r33');
SELECT id FROM cq_r33 ORDER BY id;

-- (34) ANSI INNER JOIN syntax : the fromlist contains a JoinExpr
--      rather than two flat RangeTblRefs, but the classifier
--      descends into JOIN_INNER nodes and still recognises the
--      two underlying sources.  Promotes to TID with both
--      sources listed.
CREATE TEMP TABLE cq_r34 AS
  SELECT a.id FROM cq_tid a INNER JOIN cq_tid2 b ON a.id = b.n;
SELECT remove_provenance('cq_r34');
SELECT id FROM cq_r34 ORDER BY id;

-- (35) CROSS JOIN syntax (also JOIN_INNER in PG) : the shape is
--      accepted, but each row of a source is in several rows of the
--      result, so OPAQUE.
CREATE TEMP TABLE cq_r35 AS
  SELECT a.id FROM cq_tid a CROSS JOIN cq_tid2 b;
SELECT remove_provenance('cq_r35');
SELECT id FROM cq_r35 ORDER BY id;

-- (36) LEFT OUTER JOIN : NULL-padding rows break per-row TID, so
--      the classifier stays OPAQUE on outer joins.
CREATE TEMP TABLE cq_r36 AS
  SELECT a.id FROM cq_tid a LEFT JOIN cq_tid2 b ON a.id = b.n;
SELECT remove_provenance('cq_r36');
SELECT id FROM cq_r36 ORDER BY id;

DROP TABLE cq_derived_a;
DROP TABLE cq_derived_b;
SELECT remove_provenance('cq_tid3');
DROP TABLE cq_tid3;

-- ---------------------------------------------------------------
-- BID block-key preservation under projection / GROUP BY.
-- The classifier now checks that the BID source's block-key
-- column(s) survive in the outer target list (resolved through
-- any RTE_SUBQUERY descent); a dropped block-key downgrades to
-- OPAQUE.  GROUP BY exactly on the source's block-key
-- (no aggregate, no extra group columns) collapses the relation
-- to one row per block and reports TID -- the key tokens of
-- distinct blocks are independent gate_input leaves.
-- ---------------------------------------------------------------

-- (37) Projection keeps the block-key column k : stays BID.
CREATE TEMP TABLE cq_r37 AS SELECT k FROM cq_bid;
SELECT remove_provenance('cq_r37');
SELECT k FROM cq_r37 ORDER BY k;

-- (38) Projection drops k : downgrades to OPAQUE.
CREATE TEMP TABLE cq_r38 AS SELECT v FROM cq_bid;
SELECT remove_provenance('cq_r38');
SELECT v FROM cq_r38 ORDER BY v;

-- (39) Projection through a subquery still preserves BID when k
--     transitively traces back to cq_bid.k.
CREATE TEMP TABLE cq_r39 AS
  SELECT s.k FROM (SELECT k, v FROM cq_bid) s;
SELECT remove_provenance('cq_r39');
SELECT k FROM cq_r39 ORDER BY k;

-- (40) Renamed BID block-key projection : the resolution matches
--     on the underlying Var, not the output column name.
CREATE TEMP TABLE cq_r40 AS SELECT k AS block FROM cq_bid;
SELECT remove_provenance('cq_r40');
SELECT block FROM cq_r40 ORDER BY block;

-- (41) GROUP BY on the BID block-key column with no aggregate :
--     output is one row per block, so per-row independent -> TID.
CREATE TEMP TABLE cq_r41 AS SELECT k FROM cq_bid GROUP BY k;
SELECT remove_provenance('cq_r41');
SELECT k FROM cq_r41 ORDER BY k;

-- (42) GROUP BY a non-block-key column : the conditional
--     promotion refuses ; the generic shape gate then trips on
--     groupClause and the classifier reports OPAQUE.
CREATE TEMP TABLE cq_r42 AS SELECT v FROM cq_bid GROUP BY v;
SELECT remove_provenance('cq_r42');
SELECT v FROM cq_r42 ORDER BY v;

-- (43) GROUP BY block-key WITH aggregate : the aggregate breaks
--     per-row independence (each output row is now a composite of
--     the block's rows under the aggregate), so the promotion
--     refuses on @c hasAggs and the result is OPAQUE.
CREATE TEMP TABLE cq_r43 AS
  SELECT k, count(*) AS c FROM cq_bid GROUP BY k;
SELECT remove_provenance('cq_r43');
SELECT k, c FROM cq_r43 ORDER BY k;

-- ---------------------------------------------------------------
-- Joins that repeat the token of a source row.  Two rows of the result
-- that share a token are neither independent nor exclusive, so a join
-- keeps the kind of its source only when each tracked row joins with at
-- most one row of the other relations: those are reached through
-- equalities on a unique key.  The queries are only planned: the notice
-- is what is tested.
-- ---------------------------------------------------------------
CREATE TABLE cq_many (id int, w int);
CREATE TABLE cq_one (id int PRIMARY KEY, grp int);
CREATE TABLE cq_grp (g bigint, h int, UNIQUE (g, h));
CREATE UNIQUE INDEX cq_many_partial ON cq_many (id) WHERE w = 0;
CREATE UNIQUE INDEX cq_many_expr ON cq_many ((id + w));
CREATE VIEW cq_claim AS SELECT t.id, m.w FROM cq_tid t JOIN cq_many m ON t.id = m.id;

-- (44) Untracked relation without a unique key (partial indexes and
--      indexes on expressions do not count) : OPAQUE, also through a view.
EXPLAIN (COSTS OFF) SELECT t.id FROM cq_tid t, cq_many m WHERE t.id = m.id \g /dev/null
EXPLAIN (COSTS OFF) SELECT * FROM cq_claim \g /dev/null
EXPLAIN (COSTS OFF) SELECT b.k FROM cq_bid b, cq_many m WHERE b.k = m.id \g /dev/null
-- (45) Lookup by a unique key : the kind of the source is kept.
EXPLAIN (COSTS OFF) SELECT t.id FROM cq_tid t, cq_one o WHERE t.id = o.id \g /dev/null
EXPLAIN (COSTS OFF) SELECT id FROM cq_tid JOIN cq_one USING (id) \g /dev/null
EXPLAIN (COSTS OFF) SELECT b.k FROM cq_bid b JOIN cq_one o ON o.id = b.k \g /dev/null
EXPLAIN (COSTS OFF) SELECT s.id FROM (SELECT id FROM cq_tid) s, cq_one o WHERE s.id = o.id \g /dev/null
-- (46) A key of several columns, reached through another relation (with
--      an equality between two integer types) and a constant.
EXPLAIN (COSTS OFF) SELECT t.id FROM cq_tid t, cq_one o, cq_grp g
  WHERE t.id = o.id AND o.grp = g.g AND g.h = 1 \g /dev/null
-- (47) Same with half of the key, or with an inequality : OPAQUE.
EXPLAIN (COSTS OFF) SELECT t.id FROM cq_tid t, cq_one o, cq_grp g
  WHERE t.id = o.id AND o.grp = g.g \g /dev/null
EXPLAIN (COSTS OFF) SELECT t.id FROM cq_tid t, cq_one o WHERE t.id <= o.id \g /dev/null
-- (48) Two tracked relations, with a key on one side only : the rows of
--      the other side are repeated.
CREATE TABLE cq_fact (id int);
SELECT add_provenance('cq_fact');
EXPLAIN (COSTS OFF) SELECT t.id FROM cq_tid t, cq_fact f WHERE t.id = f.id \g /dev/null
-- (49) A parent table : its key does not hold over its children.
CREATE TABLE cq_child () INHERITS (cq_one);
EXPLAIN (COSTS OFF) SELECT t.id FROM cq_tid t, cq_one o WHERE t.id = o.id \g /dev/null
EXPLAIN (COSTS OFF) SELECT t.id FROM cq_tid t, ONLY cq_one o WHERE t.id = o.id \g /dev/null
-- (50) UNION ALL of two tables derived from the same one : they share
--      its tokens.
CREATE TABLE cq_copy1 AS SELECT id, provsql FROM cq_tid;
CREATE TABLE cq_copy2 AS SELECT id, provsql FROM cq_tid;
EXPLAIN (COSTS OFF) SELECT id FROM cq_copy1 UNION ALL SELECT id FROM cq_copy2 \g /dev/null
EXPLAIN (COSTS OFF) SELECT id FROM cq_copy1 UNION ALL SELECT n FROM cq_tid2 \g /dev/null
-- (51) The kind recorded for a table created from such a join.
SET provsql.classify_top_level = off;
CREATE TABLE cq_net AS SELECT t.id, m.w FROM cq_tid t, cq_many m WHERE t.id = m.id;
CREATE TABLE cq_net_key AS SELECT t.id FROM cq_tid t, ONLY cq_one o WHERE t.id = o.id;
SELECT (get_table_info('cq_net'::regclass::oid)).kind AS repeated,
       (get_table_info('cq_net_key'::regclass::oid)).kind AS by_key;
DROP VIEW cq_claim;
DROP TABLE cq_net, cq_net_key, cq_copy1, cq_copy2, cq_fact, cq_child, cq_one,
  cq_many, cq_grp;

-- Cleanup ------------------------------------------------------------
SELECT remove_provenance('cq_tid');
SELECT remove_provenance('cq_tid2');
SELECT remove_provenance('cq_bid');
SELECT remove_provenance('cq_opaque');
DROP TABLE cq_tid, cq_tid2, cq_bid, cq_opaque, cq_plain;
