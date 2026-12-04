#!/bin/bash
# Which method the cost-based chooser runs, per setting and requested
# guarantee, and how it compares with running each method by name.
#
# Every request runs in a new session, so that no compiled d-DNNF is reused
# from an earlier request.  Before the timed statement, the session evaluates a
# read-once circuit, so that loading the extension is not part of the time; this
# compiles nothing.  The database named by the first argument is
# created by the script, which refuses to use an existing one.
#
#   test/bench/method_choice_bench.sh <new database> <output directory>
#
# Environment: REPS (rounds, default 10), TIMEOUT (limit of a request
# to the chooser, in seconds, default 600s), NAMED_TIMEOUT (limit of a call by name,
# default 60s).  Output: choice.csv, own.csv, times.csv, tokens.csv, load.txt,
# summary.txt, versions.txt.
set -u -o pipefail
DB=${1:?new database name}; OUT=${2:?output directory}
REPS=${REPS:-10}; TIMEOUT=${TIMEOUT:-600s}; NAMED_TIMEOUT=${NAMED_TIMEOUT:-60s}
METHODS="independent inversion-free mobius sieve tree-decomposition compilation possible-worlds d-tree d-tree-eps karp-luby stopping-rule monte-carlo"
mkdir -p "$OUT" || exit 1
for f in choice.csv own.csv times.csv load.txt summary.txt versions.txt; do
  [ -e "$OUT/$f" ] && { echo "$OUT/$f exists" >&2; exit 1; }
done
createdb "$DB" || exit 1
export PGOPTIONS="-c lc_messages=C"
psql -d "$DB" -Xq -v ON_ERROR_STOP=1 >/dev/null <<'SQL' || exit 1
SET client_min_messages = warning;
CREATE EXTENSION provsql CASCADE;
SET search_path TO public, provsql;
SET provsql.provenance = 'semiring';
CREATE TABLE tok(seq serial, setting text, tok uuid);

-- Hand-built circuits
CREATE TABLE v(id int);
INSERT INTO v SELECT generate_series(1, 300);
SELECT add_provenance('v');
DO $$ BEGIN PERFORM set_prob(provsql, 0.3) FROM v; END $$;
SET provsql.active = off;
DO $$
DECLARE c uuid[]; cl uuid[]; cv uuid[]; acc uuid; i int; j int; k int;
BEGIN
  SELECT array_agg(provsql::uuid ORDER BY id) INTO c FROM v;
  cl := ARRAY[]::uuid[];
  FOR i IN 1..10 LOOP cl := cl || provenance_times(c[2*i-1], c[2*i]); END LOOP;
  INSERT INTO tok(setting,tok) VALUES ('read-once', provenance_plus(cl));
  cl := ARRAY[]::uuid[];
  FOR i IN 1..8 LOOP FOR j IN i+1..8 LOOP cl := cl || provenance_times(c[i],c[j]); END LOOP; END LOOP;
  INSERT INTO tok(setting,tok) VALUES ('few tuples', provenance_plus(cl));
  cl := ARRAY[]::uuid[];
  FOR i IN 1..160 LOOP cl := cl || provenance_times(c[i], c[1+(i%160)]); END LOOP;
  INSERT INTO tok(setting,tok) VALUES ('low-treewidth circuit', provenance_plus(cl));
  cl := ARRAY[]::uuid[];
  FOR i IN 1..6 LOOP
    cv := ARRAY[]::uuid[];
    FOR k IN 0..6 LOOP cv := cv || c[1 + ((i+k) % 12)]; END LOOP;
    cl := cl || provenance_times(VARIADIC cv);
  END LOOP;
  INSERT INTO tok(setting,tok) VALUES ('small DNF', provenance_plus(cl));
  acc := NULL;
  FOR i IN 1..18 LOOP FOR j IN i+1..18 LOOP
    IF acc IS NULL THEN acc := provenance_plus(ARRAY[c[i],c[j]]);
    ELSE acc := provenance_times(acc, provenance_plus(ARRAY[c[i],c[j]])); END IF;
  END LOOP; END LOOP;
  INSERT INTO tok(setting,tok) VALUES ('large clique', acc);
END $$;
RESET provsql.active;

-- Dense join: R(x), S(x,y,z), T(y), z projected out first
CREATE TABLE dr(x int); CREATE TABLE ds(x int, y int, z int); CREATE TABLE dt(y int);
INSERT INTO dr SELECT generate_series(1,12); INSERT INTO dt SELECT generate_series(1,12);
INSERT INTO ds SELECT i,j,l FROM generate_series(1,12) i, generate_series(1,12) j, generate_series(1,10) l;
SELECT add_provenance('dr'); SELECT add_provenance('ds'); SELECT add_provenance('dt');
DO $$ BEGIN PERFORM set_prob(provenance(),0.3) FROM dr; PERFORM set_prob(provenance(),0.3) FROM dt;
            PERFORM set_prob(provenance(),0.02) FROM ds; END $$;
CREATE TABLE q_dense AS SELECT provenance() AS p FROM (SELECT DISTINCT 1
  FROM dr, (SELECT DISTINCT x,y FROM ds) d2, dt WHERE dr.x=d2.x AND d2.y=dt.y) q;

-- Inversion-free UCQ
SET provsql.provenance = 'boolean';
CREATE TABLE is1(x int, c2 int); CREATE TABLE ia(x int, c2 int); CREATE TABLE ib(x int, c2 int);
INSERT INTO is1 SELECT 1,g FROM generate_series(1,14) g;
INSERT INTO ia SELECT 1,g FROM generate_series(1,14) g;
INSERT INTO ib SELECT 1,g FROM generate_series(1,14) g;
SELECT add_provenance('is1'); SELECT add_provenance('ia'); SELECT add_provenance('ib');
DO $$ BEGIN PERFORM set_prob(provsql,0.3) FROM is1; PERFORM set_prob(provsql,0.3) FROM ia;
            PERFORM set_prob(provsql,0.3) FROM ib; END $$;
CREATE TABLE q_inv AS SELECT s1.x, provenance() AS p FROM is1 s1, ia a, is1 s2, ib b
  WHERE s1.x=a.x AND s1.c2=a.c2 AND s1.x=s2.x AND s2.x=b.x AND s2.c2=b.c2 GROUP BY s1.x;

-- Bounded joint width
CREATE TABLE jr(x int); CREATE TABLE js(x int, y int); CREATE TABLE jt(y int);
INSERT INTO jr SELECT generate_series(1,3); INSERT INTO jt SELECT generate_series(1,3);
INSERT INTO js SELECT i,j FROM generate_series(1,3) i, generate_series(1,3) j;
SELECT add_provenance('jr'); SELECT add_provenance('js'); SELECT add_provenance('jt');
DO $$ BEGIN PERFORM set_prob(provsql,0.4) FROM jr; PERFORM set_prob(provsql,0.4) FROM js;
            PERFORM set_prob(provsql,0.4) FROM jt; END $$;
SET provsql.mobius = off; SET provsql.joint_width = on;
CREATE TABLE q_jw AS SELECT provenance() AS p FROM (
  SELECT DISTINCT 1 FROM jr, js, jt WHERE jr.x=js.x AND js.y=jt.y) q;

-- Hierarchical CQ without self-joins
SET provsql.joint_width = off;
CREATE TABLE ha(x int, y int); CREATE TABLE hb(x int, y int);
INSERT INTO ha SELECT 1,g FROM generate_series(1,8) g; INSERT INTO hb SELECT 1,g FROM generate_series(1,8) g;
SELECT add_provenance('ha'); SELECT add_provenance('hb');
DO $$ BEGIN PERFORM set_prob(provsql,0.3) FROM ha; PERFORM set_prob(provsql,0.3) FROM hb; END $$;
CREATE TABLE q_sq AS SELECT a.x, provenance() AS p FROM ha a, hb b WHERE a.x=b.x GROUP BY a.x;

-- Moebius-safe UCQ (q9)
SET provsql.mobius = on;
CREATE TABLE mr(x int); CREATE TABLE mt(y int);
CREATE TABLE m1(x int, y int); CREATE TABLE m2(x int, y int); CREATE TABLE m3(x int, y int);
INSERT INTO mr SELECT generate_series(1,3); INSERT INTO mt SELECT generate_series(1,3);
INSERT INTO m1 SELECT i,j FROM generate_series(1,3) i, generate_series(1,3) j;
INSERT INTO m2 SELECT * FROM m1; INSERT INTO m3 SELECT * FROM m1;
SELECT add_provenance('mr'); SELECT add_provenance('mt');
SELECT add_provenance('m1'); SELECT add_provenance('m2'); SELECT add_provenance('m3');
DO $$ BEGIN PERFORM set_prob(provsql,0.1) FROM mr; PERFORM set_prob(provsql,0.1) FROM mt;
  PERFORM set_prob(provsql,0.1) FROM m1; PERFORM set_prob(provsql,0.1) FROM m2;
  PERFORM set_prob(provsql,0.1) FROM m3; END $$;
CREATE TABLE q_mob AS SELECT provenance() AS p FROM (
      SELECT 1 FROM mr, m1 a1, m3 a3, mt t3 WHERE mr.x=a1.x AND a3.y=t3.y
      UNION SELECT 1 FROM m1 b1, m2 b2, m3 b3, mt tb WHERE b1.x=b2.x AND b1.y=b2.y AND b3.y=tb.y
      UNION SELECT 1 FROM m2 c2, m3 c3, m3 c3b, mt tc WHERE c2.x=c3.x AND c2.y=c3.y AND c3b.y=tc.y
      UNION SELECT 1 FROM mr d, m1 d1, m1 d1b, m2 d2, m2 d2b, m3 d3
        WHERE d.x=d1.x AND d1b.x=d2.x AND d1b.y=d2.y AND d2b.x=d3.x AND d2b.y=d3.y) qq;
RESET provsql.mobius; RESET provsql.joint_width;

-- Reachability over a cyclic ladder
CREATE TABLE e(src int, dst int);
INSERT INTO e SELECT i,i+1 FROM generate_series(1,23) i;
INSERT INTO e SELECT 24+i,25+i FROM generate_series(1,23) i;
INSERT INTO e SELECT i,24+i FROM generate_series(1,24) i;
INSERT INTO e SELECT 24+i,i FROM generate_series(1,24) i;
SELECT add_provenance('e');
DO $$ BEGIN PERFORM set_prob(provenance(),0.9) FROM e; END $$;
CREATE TABLE q_reach AS WITH RECURSIVE reach(node) AS (
    SELECT 1 UNION SELECT e.dst FROM e JOIN reach r ON e.src = r.node)
  SELECT node, provenance() AS p FROM reach;

SET provsql.active = off;
INSERT INTO tok(setting,tok)
  SELECT 'hierarchical CQ', p FROM q_sq UNION ALL SELECT 'inversion-free UCQ', p FROM q_inv
  UNION ALL SELECT 'Moebius-safe UCQ', p FROM q_mob
  UNION ALL SELECT 'reachability', p FROM q_reach WHERE node=48
  UNION ALL SELECT 'bounded joint width', p FROM q_jw UNION ALL SELECT 'dense join', p FROM q_dense;
SQL
psql -d "$DB" -XAt -c "SELECT version()" -c "SELECT 'provsql '||extversion FROM pg_extension WHERE extname='provsql'" \
  -c "SELECT name,preference FROM provsql.tools WHERE available" > "$OUT/versions.txt"

WARM=$(psql -d "$DB" -XAtc "SELECT tok FROM public.tok WHERE setting='read-once'")
REQUESTS=("exact|exact|" "rel0.1|relative|epsilon=0.1,delta=0.05"
          "rel0.3|relative|epsilon=0.3,delta=0.2" "add0.1|additive|epsilon=0.1,delta=0.05")
# call <token> <method> <args> <timeout> [verbose]: "ms;method;value" of one new session
call() {
  local a=NULL; [ -n "$3" ] && a="'$3'"
  # If the server ignores statement_timeout, stop waiting 30s past the limit and
  # count a timeout; its backend may go on running, hence the warning
  { PGOPTIONS="-c lc_messages=C -c statement_timeout=$4" timeout "$(( ${4%s} + 30 ))" psql -d "$DB" -XAtq \
    -c "SET search_path TO public, provsql" -c "SELECT probability_evaluate('$WARM'::uuid)" \
    -c "SET provsql.last_eval_method=''" -c "SET provsql.verbose_level=${5:-0}" -c '\timing on' \
    -c "SELECT probability_evaluate('$1'::uuid,'$2',$a)" -c '\timing off' \
    -c "SHOW provsql.last_eval_method" 2>&1 </dev/null
    [ $? -eq 124 ] && { echo "statement timeout"
      echo "$2 ignored statement_timeout: its backend may still be running" >&2; }; } | awk '
      /statement timeout/{err="timeout"} /ERROR/&&!/statement timeout/{err="error"}
      /kind=method/{own=$0; sub(/.* ms=/,"",own)}
      /^Time: /{ms=$2} /^[0-9.e+-]+$/{val=$0} {last=$0}
      END{if(err!="")print ms";"err";;"own; else print ms";"last";"val";"own}'
}
# Mean and, with two values or more, sample standard deviation of the input
mean() { awk '{s+=$1; q+=$1*$1; n++} END{m=s/n; v=n>1?(q-n*m*m)/(n-1):0
  printf (n>1?"%.3f±%.3f":"%.3f"), m, sqrt(v>0?v:0)}'; }

echo "setting;request;run;ms;method;value;own_ms" > "$OUT/choice.csv"
echo "setting;request;ms;method;value;own_ms" > "$OUT/own.csv"
echo "setting;request;method;run;ms;outcome" > "$OUT/times.csv"
psql -d "$DB" -XAtF';' -c "SELECT setting,tok FROM public.tok ORDER BY seq" > "$OUT/tokens.csv"
# Each round runs every request and every method once, so that a change in the
# load of the machine affects them alike.  What fails or times out is not rerun.
declare -A stop
for ((i=1; i<=REPS; i++)); do
while IFS=';' read -r s t; do
  for rq in "${REQUESTS[@]}"; do
    IFS='|' read -r label kind args <<< "$rq"
    if [ -z "${stop["$s;$label"]:-}" ]; then
      r=$(call "$t" "$kind" "$args" "$TIMEOUT"); echo "$s;$label;$i;$r" >> "$OUT/choice.csv"
      case "$r" in
        *";timeout;"*|*";error;"*) stop["$s;$label"]=1;;
        *)
          # A separate verbose run gives the time of the chosen method alone,
          # without the messages counting in the total above
          echo "$s;$label;$(call "$t" "$kind" "$args" "$TIMEOUT" 50)" >> "$OUT/own.csv";;
      esac
    fi
    for m in $METHODS; do
      [ -n "${stop["$s;$label;$m"]:-}" ] && continue
      a=""; n=${m%-eps}
      case "$m:$kind" in
        karp-luby:exact|stopping-rule:exact|monte-carlo:exact|monte-carlo:relative) continue;;
        # d-tree is the exact call, d-tree-eps the one given the accuracy
        d-tree-eps:exact) continue;;
        d-tree-eps:*) a="$args,kind=$kind";;
        karp-luby:*|stopping-rule:*|monte-carlo:*) a=$args;;
      esac
      r=$(call "$t" "$n" "$a" "$NAMED_TIMEOUT"); echo "$s;$label;$m;$i;${r%%;*};$(echo "$r"|cut -d';' -f2)" >> "$OUT/times.csv"
      case "$r" in *";timeout;"*|*";error;"*) stop["$s;$label;$m"]=1;; esac
    done
  done
done < "$OUT/tokens.csv"
uptime >> "$OUT/load.txt"
done

{ echo "Choices (method x number of runs)"
  awk -F';' 'NR>1{k=$1" | "$2; c[k" -> "$5]++} END{for(x in c)print x" x"c[x]}' "$OUT/choice.csv" | sort
  echo; echo "Mean times in ms (± standard deviation): chooser (total), chosen method alone, then methods by name"
  while IFS=';' read -r s t; do for l in exact rel0.1 rel0.3 add0.1; do
    grep -q "^$s;$l;" "$OUT/times.csv" || continue
    printf '%s | %s | chooser %s' "$s" "$l" "$(awk -F';' -v s="$s" -v l="$l" '$1==s&&$2==l{print ($5=="timeout")?"timeout":$4}' "$OUT/choice.csv" | { x=$(cat); case "$x" in *timeout*) echo timeout;; *) echo "$x"|mean;; esac; })"
    printf ' (own %s)' "$(awk -F';' -v s="$s" -v l="$l" '$1==s&&$2==l&&$6!=""{print $6}' "$OUT/own.csv" | { x=$(cat); [ -z "$x" ] && echo - || echo "$x" | mean; })"
    for m in $METHODS; do
      x=$(awk -F';' -v s="$s" -v l="$l" -v m="$m" '$1==s&&$2==l&&$3==m{print ($6=="timeout"||$6=="error")?$6:$5}' "$OUT/times.csv"); [ -z "$x" ] && continue
      case "$x" in *timeout*) x=timeout;; *error*) x=n/a;; *) x=$(echo "$x"|mean);; esac
      printf ' | %s %s' "$m" "$x"
    done; echo
  done; done < "$OUT/tokens.csv"
} > "$OUT/summary.txt"
cat "$OUT/summary.txt"
