\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- The tutorial of the user guide (doc/source/user/tutorial.rst, on the data of
-- doc/tutorial/setup.sql): the results its text relies on.

-- The suspects, who are also the witnesses
CREATE TABLE person (
    id integer PRIMARY KEY,
    name text NOT NULL,
    reliability double precision NOT NULL
);

CREATE TABLE room (
    id integer PRIMARY KEY,
    name text NOT NULL
);

-- According to witness, person was in room at the given time
CREATE TABLE statement (
    witness integer NOT NULL REFERENCES person(id),
    "time" time NOT NULL,
    person integer NOT NULL REFERENCES person(id),
    room integer NOT NULL REFERENCES room(id),
    PRIMARY KEY (witness, "time", person)
);

COPY person (id, name, reliability) FROM stdin;
0	Theodora	0.68
1	Bart	0.91
2	Daisey	0.72
3	Edwin	0.6
4	Kyra	0.64
5	Norah	0.7
6	Alaine	0.55
7	Demetra	0.69
8	Jody	0.78
9	Karleen	0.77
10	Jack	0.9
11	Ginny	0.7
12	Shelli	0.7
13	Santina	0.85
14	Titus	0.3
15	Roman	0.74
16	Sheri	0.77
17	Harriette	0.84
18	Audrey	0.82
\.

COPY room (id, name) FROM stdin;
0	Terrace
1	Greenhouse
2	Music room
3	Hall
4	Billiard room
5	Dining room
6	Drawing room
7	Kitchen
8	Cellar
9	Library
\.

COPY statement (witness, "time", person, room) FROM stdin;
0	22:30:00	9	8
0	23:00:00	7	3
0	20:30:00	18	1
0	22:00:00	0	5
0	19:30:00	12	0
0	22:30:00	6	7
0	23:30:00	15	1
0	20:30:00	1	7
0	19:00:00	3	3
0	21:30:00	9	8
0	20:00:00	15	0
0	22:30:00	4	0
1	21:00:00	0	9
1	20:00:00	10	6
1	22:30:00	14	0
1	19:00:00	11	9
1	19:30:00	0	1
1	22:30:00	16	5
1	20:30:00	6	8
1	22:30:00	0	5
1	19:30:00	11	5
1	20:30:00	12	4
1	23:00:00	12	0
2	22:30:00	17	7
2	21:30:00	8	8
2	18:30:00	12	3
2	22:30:00	1	6
2	20:30:00	9	6
2	20:30:00	0	9
2	22:30:00	16	5
2	23:00:00	18	3
2	22:00:00	6	7
2	23:30:00	4	0
2	18:00:00	2	8
3	21:00:00	3	8
3	23:00:00	3	2
3	18:00:00	0	8
3	20:30:00	16	5
3	19:30:00	1	7
3	18:00:00	16	2
3	22:30:00	10	9
3	19:00:00	11	9
3	18:00:00	18	1
3	18:00:00	15	6
4	21:00:00	17	6
4	21:00:00	7	4
4	19:00:00	18	1
4	20:00:00	13	1
4	23:00:00	11	3
4	22:00:00	4	0
4	23:00:00	4	0
4	19:30:00	12	0
4	22:30:00	15	5
4	23:30:00	16	5
4	22:30:00	13	1
4	22:30:00	12	6
5	19:30:00	13	8
5	23:30:00	3	2
5	20:00:00	16	5
5	19:00:00	9	6
5	18:00:00	8	3
5	21:30:00	10	2
5	19:30:00	5	3
5	18:30:00	0	8
5	20:30:00	17	6
5	23:00:00	7	3
6	22:30:00	16	9
6	23:30:00	7	5
6	23:00:00	10	1
6	23:00:00	13	0
6	20:30:00	9	2
6	23:30:00	17	2
6	21:30:00	11	8
6	22:00:00	17	7
6	21:00:00	16	5
7	22:00:00	11	0
7	23:30:00	18	6
7	23:30:00	12	1
7	21:30:00	0	9
7	19:30:00	12	0
7	20:00:00	12	0
7	19:00:00	2	2
7	22:00:00	17	8
7	20:30:00	15	0
7	20:00:00	17	3
7	18:30:00	18	1
7	23:30:00	0	5
8	22:00:00	8	5
8	22:30:00	1	6
8	23:00:00	6	7
8	21:30:00	13	1
8	20:30:00	12	4
8	23:30:00	17	2
8	20:00:00	16	5
8	18:00:00	13	0
8	22:30:00	18	3
9	21:00:00	16	5
9	23:00:00	16	5
9	18:00:00	0	8
9	18:00:00	16	2
9	22:30:00	2	6
9	20:30:00	9	6
9	22:30:00	8	5
9	20:00:00	2	2
9	22:30:00	11	3
9	20:30:00	13	1
9	22:30:00	3	2
9	19:30:00	0	1
10	20:00:00	8	9
10	21:30:00	14	4
10	19:30:00	0	1
10	22:00:00	18	3
10	20:30:00	2	6
10	19:00:00	18	1
10	23:00:00	11	3
10	21:00:00	18	2
10	22:30:00	5	9
10	23:00:00	0	0
10	20:30:00	12	4
10	22:30:00	10	8
10	18:30:00	2	8
11	22:30:00	3	2
11	21:30:00	5	5
11	22:30:00	4	0
11	23:30:00	14	8
11	22:30:00	17	7
11	22:30:00	12	6
11	22:00:00	8	5
11	22:00:00	16	9
11	23:00:00	8	2
11	19:30:00	7	4
11	19:00:00	11	9
11	21:00:00	17	6
12	22:30:00	15	5
12	23:00:00	5	8
12	23:00:00	6	7
12	23:30:00	10	1
12	22:30:00	18	3
12	19:00:00	4	1
12	23:30:00	3	2
12	19:00:00	16	5
12	21:30:00	16	5
12	18:30:00	2	8
13	18:00:00	9	8
13	21:00:00	1	0
13	20:30:00	7	4
13	20:30:00	2	5
13	20:30:00	8	5
13	19:00:00	13	8
13	21:00:00	3	8
13	22:00:00	7	8
13	18:00:00	1	0
13	18:00:00	2	8
13	19:30:00	11	5
14	21:00:00	3	8
14	21:00:00	11	8
14	18:00:00	10	6
14	20:30:00	15	0
14	23:30:00	17	2
14	18:30:00	18	1
14	23:00:00	13	6
14	22:30:00	5	0
14	20:00:00	7	4
14	19:00:00	6	1
14	23:00:00	14	8
14	19:00:00	8	3
15	19:00:00	13	8
15	20:30:00	10	2
15	22:30:00	2	6
15	22:30:00	6	7
15	22:00:00	1	6
15	22:00:00	5	6
15	23:30:00	1	4
15	21:30:00	16	5
15	19:30:00	17	2
15	22:00:00	6	2
15	18:30:00	13	8
15	20:00:00	9	6
16	22:00:00	14	5
16	22:30:00	8	5
16	22:30:00	14	0
16	22:30:00	7	3
16	22:00:00	13	1
16	20:00:00	2	2
16	22:00:00	18	3
16	18:30:00	10	6
16	21:30:00	17	7
16	19:00:00	18	1
17	19:00:00	11	9
17	18:00:00	5	2
17	18:30:00	6	1
17	19:00:00	6	1
17	18:00:00	8	3
17	23:00:00	0	5
17	22:30:00	0	5
17	19:30:00	15	0
17	19:00:00	18	1
17	20:00:00	10	6
18	22:30:00	9	8
18	20:00:00	6	4
18	18:30:00	5	3
18	22:30:00	13	1
18	23:00:00	17	7
18	18:30:00	13	8
18	18:30:00	9	8
18	20:30:00	16	5
18	22:30:00	7	3
\.

SELECT add_provenance('person');
SELECT create_provenance_mapping('witness_mapping', 'person', 'name');
CREATE TABLE guest AS SELECT id, name FROM person;
SELECT remove_provenance('guest');

CREATE VIEW claim AS
SELECT w.name AS witness, s.time, g.name AS person, r.name AS room
FROM statement s
  JOIN person w ON s.witness = w.id
  JOIN guest g  ON s.person  = g.id
  JOIN room r   ON s.room    = r.id;

-- Step 3: contradictions
CREATE TABLE tut_result AS
SELECT a.time, a.person, a.room AS room1, b.room AS room2,
       probability_evaluate(provenance()) AS p
FROM claim a JOIN claim b
  ON a.person = b.person AND a.time = b.time AND a.room < b.room;
SELECT remove_provenance('tut_result');
SELECT count(*) AS contradictions FROM tut_result;
DROP TABLE tut_result;

-- Steps 4 and 5: suspects
CREATE VIEW suspects AS
  SELECT person FROM claim WHERE time = '22:30' AND room = 'Library'
EXCEPT
  SELECT person FROM claim WHERE time = '22:30' AND room <> 'Library';
CREATE TABLE tut_result AS SELECT person FROM suspects WHERE present(provenance());
SELECT remove_provenance('tut_result');
SELECT count(*) AS plain_answers FROM tut_result;
DROP TABLE tut_result;

DO $$ BEGIN PERFORM set_prob(provenance(), reliability) FROM person; END $$;
CREATE TABLE tut_result AS
SELECT person, round(probability_evaluate(provenance())::numeric, 3) AS prob
FROM suspects;
SELECT remove_provenance('tut_result');
SELECT * FROM tut_result ORDER BY prob DESC;
DROP TABLE tut_result;
CREATE TABLE tut_result AS
SELECT person, sr_formula(provenance(), 'witness_mapping') AS evidence
FROM suspects WHERE person IN ('Jack', 'Norah');
SELECT remove_provenance('tut_result');
SELECT * FROM tut_result ORDER BY person;
DROP TABLE tut_result;

-- Steps 6 to 8: scenarios
CREATE VIEW scenario AS
  SELECT name FROM guest
EXCEPT
  SELECT g.name
  FROM guest g JOIN claim c
    ON c.time = '22:30' AND (c.person = g.name) <> (c.room = 'Library');
CREATE VIEW scenario2 AS
  SELECT name FROM guest
EXCEPT
  SELECT g.name
  FROM guest g JOIN claim c
    ON c.time = '22:30' AND (c.person = g.name) <> (c.room = 'Library')
       AND c.witness <> g.name;
CREATE VIEW scenario3 AS
  SELECT name FROM scenario2
EXCEPT
  SELECT g.name
  FROM guest g JOIN (
    SELECT a.witness AS witness1, b.witness AS witness2
    FROM claim a JOIN claim b
      ON a.person = b.person AND a.time = b.time AND a.room < b.room
  ) contradiction ON g.name NOT IN (witness1, witness2);
CREATE TABLE verdict AS
SELECT name, probability_evaluate(provenance()) AS p FROM scenario;
CREATE TABLE verdict2 AS
SELECT name, probability_evaluate(provenance()) AS p FROM scenario2;
CREATE TABLE verdict3 AS
SELECT name, probability_evaluate(provenance()) AS p FROM scenario3;
SELECT remove_provenance('verdict');
SELECT remove_provenance('verdict2');
SELECT remove_provenance('verdict3');
SELECT name, round(p1::numeric, 3) AS step6, round(p2::numeric, 3) AS step7,
       round(p3::numeric, 3) AS step8
FROM (
  SELECT name, v1.p / sum(v1.p) OVER () AS p1, v2.p / sum(v2.p) OVER () AS p2,
         v3.p / sum(v3.p) OVER () AS p3
  FROM verdict v1 JOIN verdict2 v2 USING (name) JOIN verdict3 v3 USING (name)
) t WHERE name IN ('Jack', 'Norah') ORDER BY name;

-- Step 9: reliability of the witnesses, given each scenario
CREATE TABLE tut_result AS
SELECT name, reliability,
       round(probability_evaluate(provenance() |
         (SELECT provenance() FROM scenario3 WHERE name = 'Jack')
       )::numeric, 3) AS if_jack,
       round(probability_evaluate(provenance() |
         (SELECT provenance() FROM scenario3 WHERE name = 'Norah')
       )::numeric, 3) AS if_norah
FROM person;
SELECT remove_provenance('tut_result');
SELECT * FROM tut_result
WHERE reliability <> if_jack OR reliability <> if_norah ORDER BY name;

DROP TABLE tut_result, verdict, verdict2, verdict3, witness_mapping;
DROP VIEW scenario3, scenario2, scenario, suspects, claim;
DROP TABLE statement, guest, room, person;
