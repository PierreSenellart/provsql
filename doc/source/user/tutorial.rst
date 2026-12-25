.. nb:name: tutorial
.. nb:database: tutorial

Tutorial: Who Killed Daphine?
==============================

This tutorial introduces the core ProvSQL features through a self-contained
crime mystery. **Part I** covers the basic workflow: add provenance to a
table, query it, read the provenance of the results, and compute their
probability. **Part II** reopens the case with logical constraints and
Bayesian updating.

The Scenario
------------

Daphine invited 19 guests to spend the evening in her manor. In the
morning, she was found dead in the library, next to a clock that had
stopped when it fell with her. The police established the following facts:

* She died in the **library**, at **22:30**.
* She was then **alone with her murderer**.
* The murderer is one of the 19 guests, and acted alone.

The police asked the guests who was in which room during the evening. A
statement tells where a person was, not where the witness was standing:
rooms have windows and doors, and voices carry. Each witness was also given
a *reliability* score between 0 and 1. It applies to the witness as a whole:
either all the statements of a witness can be relied upon, or none of them
tells us anything.

The witnesses are the guests. **One of them is the murderer.**

.. nb:skip

.. note::

   The tutorial reads as a sequence of ``psql`` sessions, but every
   step also runs in :doc:`studio`, the web UI for ProvSQL, where the
   provenance of each result can be explored as a clickable circuit.

Setup
-----

.. nb:skip
.. tip::

   **Prefer not to install? Use the Playground.** Open this chapter `as a
   runnable notebook in the ProvSQL Playground
   <https://provsql.org/playground/?nb=tutorial>`_, or open the bare
   `tutorial database <https://provsql.org/playground/?db=tutorial>`_ and
   run the queries as you read. The notebook shows the solutions inline,
   while this page keeps them folded.

.. nb:omit-begin

This tutorial assumes a working ProvSQL installation (see
:doc:`getting-provsql`). Download :download:`setup.sql <../../tutorial/setup.sql>`
and load it into a fresh PostgreSQL database:

.. code-block:: bash

    psql -d mydb -f setup.sql

.. nb:omit-end

.. nb:setup: ../../tutorial/setup.sql

This creates three tables:

* ``person`` -- the 19 guests, with their reliability
* ``room`` -- the 10 rooms of the manor
* ``statement`` -- the 207 statements: according to ``witness``, ``person``
  was in ``room`` at ``time``

.. nb:omit-begin

At the start of every new session, set the search path so that ProvSQL
functions can be called without the ``provsql.`` prefix:

.. code-block:: postgresql

    SET search_path TO public, provsql;

To make this persistent for the database, run
``SELECT provsql.setup_search_path();`` once; see :ref:`search-path`.

.. nb:omit-end

Part I: The Investigation
-------------------------

Step 1: Track the Witnesses
~~~~~~~~~~~~~~~~~~~~~~~~~~~

What we doubt is not each statement separately, but the witness who made
it. We therefore track the provenance of ``person``, using
:sqlfunc:`add_provenance`:

.. code-block:: postgresql

    SELECT add_provenance('person');

Every guest now has a provenance token, in an extra ``provsql`` column:

.. code-block:: postgresql

    SELECT * FROM person;

The most reliable guest is Bart, at 0.91. The least reliable is Titus, at 0.3:
he had been drinking all evening.

.. note::

   The ``provsql`` column behaves specially: you cannot filter or sort on it
   directly. Use the :sqlfunc:`provenance()` function to obtain the current
   row's token in expressions.

To display tokens in a readable way, create a *provenance mapping* from
tokens to names with :sqlfunc:`create_provenance_mapping`:

.. code-block:: postgresql

    DROP TABLE IF EXISTS witness_mapping;
    SELECT create_provenance_mapping('witness_mapping', 'person', 'name');

Step 2: Make the Statements Readable
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Create a view ``claim(witness, time, person, room)`` with the names of the
witness, of the person, and of the room, instead of their identifiers.
``person`` is needed twice, but only the *witness* should contribute to the
provenance: that a guest is called Roman is not in doubt. Read the name of
the person seen from an untracked copy:

.. code-block:: postgresql

    DROP TABLE IF EXISTS guest CASCADE;
    CREATE TABLE guest AS SELECT id, name FROM person;
    SELECT remove_provenance('guest');

.. raw:: html

   <details>
   <summary>Solution</summary>

.. code-block:: postgresql

    CREATE OR REPLACE VIEW claim AS
    SELECT w.name AS witness, s.time, g.name AS person, r.name AS room
    FROM statement s
      JOIN person w ON s.witness = w.id
      JOIN guest g  ON s.person  = g.id
      JOIN room r   ON s.room    = r.id;

.. raw:: html

   </details>

Each claim carries the token of its witness. All the claims of a witness
share the same token.

Step 3: Find Contradictions
~~~~~~~~~~~~~~~~~~~~~~~~~~~

Nobody can be in two rooms at the same time. Find all contradictions
between claims, and use :sqlfunc:`sr_formula` to show which witnesses
contradict each other.

.. raw:: html

   <details>
   <summary>Solution</summary>

.. code-block:: postgresql

    SELECT a.time, a.person, a.room AS room1, b.room AS room2,
           sr_formula(provenance(), 'witness_mapping') AS witnesses
    FROM claim a JOIN claim b
      ON a.person = b.person AND a.time = b.time AND a.room < b.room
    ORDER BY a.time, a.person;

.. raw:: html

   </details>

There are 11 contradictions. A formula such as ``Jack ⊗ Titus`` means that
the result depends on both Jack **and** Titus: they cannot both be reliable.

Step 4: Look for Suspects
~~~~~~~~~~~~~~~~~~~~~~~~~

Create a view ``suspects`` with every person who was placed in the library at
22:30, *except* those who were placed in another room at that time. Display
it.

.. raw:: html

   <details>
   <summary>Solution</summary>

.. code-block:: postgresql

    CREATE OR REPLACE VIEW suspects AS
      SELECT person FROM claim WHERE time = '22:30' AND room = 'Library'
    EXCEPT
      SELECT person FROM claim WHERE time = '22:30' AND room <> 'Library';

    SELECT person, sr_formula(provenance(), 'witness_mapping') AS evidence
    FROM suspects;

.. raw:: html

   </details>

There are three suspects. The formula ``Jack ⊖ Titus`` reads: Jack placed
this person in the library, but Titus provides an alibi.

Without provenance, there would be nothing to see. Everyone who was placed
in the library also has an alibi, so that a plain ``EXCEPT`` is empty.
ProvSQL keeps these rows, because each one is a real answer if the alibi
turns out to be worthless. Use :sqlfunc:`present` to get the plain SQL
answer:

.. code-block:: postgresql

    SELECT person FROM suspects WHERE present(provenance());

(:sqlfunc:`nonzero` is the general form, for a semiring of your choice; see
:doc:`the chapter on NULL values and zero-annotated rows <nulls>`.)

Step 5: Weigh the Evidence
~~~~~~~~~~~~~~~~~~~~~~~~~~

Use :sqlfunc:`set_prob` to make the reliability of each witness the
probability of their token:

.. code-block:: postgresql

    SELECT set_prob(provenance(), reliability) FROM person;

Then use :sqlfunc:`probability_evaluate` to compute, for each suspect, the
probability that they were placed in the library and have no valid alibi.

.. raw:: html

   <details>
   <summary>Solution</summary>

.. code-block:: postgresql

    SELECT person,
           sr_formula(provenance(), 'witness_mapping') AS evidence,
           round(probability_evaluate(provenance())::numeric, 3) AS prob
    FROM suspects
    ORDER BY prob DESC;

.. raw:: html

   </details>

Norah stands out, with a probability of 0.63; the two others are below 0.1.
A trustworthy witness, Jack, places her in the library, and her only alibi
comes from Titus, who was drunk. The police arrest Norah.

Part II: The Case Reopens
-------------------------

Norah's lawyer has three objections:

#. The suspects were examined one by one, though **exactly one** person is
   guilty.
#. The murderer is also a witness, and **has every reason to lie**.
#. Most of the statements were ignored. They say nothing about 22:30, but a
   lot about **who can be believed**.

Step 6: One Scenario per Guest
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

There are 19 possible scenarios, one per guest: "this guest is the murderer".
Since the murderer was alone with Daphine, a claim about 22:30 is
*incompatible* with a scenario in two cases: it places the murderer outside
the library, or it places somebody else in it.

Create a view ``scenario(name)`` with all guests, *except* those whose
scenario is incompatible with some claim. Display the provenance formulas for
Jack and Norah.

.. raw:: html

   <details>
   <summary>Solution</summary>

.. code-block:: postgresql

    CREATE OR REPLACE VIEW scenario AS
      SELECT name FROM guest
    EXCEPT
      SELECT g.name
      FROM guest g JOIN claim c
        ON c.time = '22:30' AND (c.person = g.name) <> (c.room = 'Library');

    SELECT name, sr_formula(provenance(), 'witness_mapping') AS condition
    FROM scenario
    WHERE name IN ('Jack', 'Norah');

.. raw:: html

   </details>

The formula of a scenario gives the condition under which it holds: ``𝟙``
(always), minus all the witnesses who contradict it. Its probability is the
probability that the evidence is consistent *if this guest is the murderer*.

What we want is the converse: the probability that this guest is the
murderer, *given* the evidence. Before hearing any witness, all guests are
equally likely to be guilty. `Bayes' rule
<https://en.wikipedia.org/wiki/Bayes%27_theorem>`_ then says to divide each
probability by their sum, so that they add up to 1:

.. code-block:: postgresql

    DROP TABLE IF EXISTS verdict;
    CREATE TABLE verdict AS
    SELECT name, probability_evaluate(provenance()) AS p FROM scenario;
    SELECT remove_provenance('verdict');

    SELECT name, round((p / sum(p) OVER ())::numeric, 3) AS prob
    FROM verdict
    ORDER BY prob DESC LIMIT 5;

(:sqlfunc:`remove_provenance` turns the result into an ordinary table: these
are now plain numbers.)

Norah is still the main suspect, at 0.650. Jack comes second, at 0.232.

Step 7: The Murderer Lies
~~~~~~~~~~~~~~~~~~~~~~~~~

In the scenario where Jack is the murderer, Jack's statements should not
count, however reliable he is thought to be. The same holds for every guest.
Create a view ``scenario2`` that adds this rule to ``scenario``, and compute
the new verdict.

.. raw:: html

   <details>
   <summary>Solution</summary>

.. code-block:: postgresql

    CREATE OR REPLACE VIEW scenario2 AS
      SELECT name FROM guest
    EXCEPT
      SELECT g.name
      FROM guest g JOIN claim c
        ON c.time = '22:30' AND (c.person = g.name) <> (c.room = 'Library')
           AND c.witness <> g.name;

    DROP TABLE IF EXISTS verdict2;
    CREATE TABLE verdict2 AS
    SELECT name, probability_evaluate(provenance()) AS p FROM scenario2;
    SELECT remove_provenance('verdict2');

    SELECT name, round((p / sum(p) OVER ())::numeric, 3) AS prob
    FROM verdict2
    ORDER BY prob DESC LIMIT 5;

.. raw:: html

   </details>

One more condition in the query, and everything changes: Jack is now at
0.747, and Norah at 0.209. Look at what Jack said about 22:30:

.. code-block:: postgresql

    SELECT * FROM claim WHERE witness = 'Jack' AND time = '22:30';

He accused Norah, and provided his own alibi. If he is the murderer, neither
statement is worth anything.

Step 8: Use the Whole Evening
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The contradictions of Step 3 matter too, whatever the time: in every
scenario, two reliable witnesses other than the murderer cannot contradict
each other. Create a view ``scenario3`` that removes from ``scenario2`` the
scenarios where this happens, and compute the final verdict.

.. raw:: html

   <details>
   <summary>Solution</summary>

.. code-block:: postgresql

    CREATE OR REPLACE VIEW scenario3 AS
      SELECT name FROM scenario2
    EXCEPT
      SELECT g.name
      FROM guest g JOIN (
        SELECT a.witness AS witness1, b.witness AS witness2
        FROM claim a JOIN claim b
          ON a.person = b.person AND a.time = b.time AND a.room < b.room
      ) contradiction ON g.name NOT IN (witness1, witness2);

    DROP TABLE IF EXISTS verdict3;
    CREATE TABLE verdict3 AS
    SELECT name, probability_evaluate(provenance()) AS p FROM scenario3;
    SELECT remove_provenance('verdict3');

    SELECT name, round((p / sum(p) OVER ())::numeric, 3) AS prob
    FROM verdict3
    ORDER BY prob DESC LIMIT 5;

.. raw:: html

   </details>

Jack reaches 0.896, and Norah falls to 0.031. The additional statements say
nothing about the murder, but two witnesses with a high reliability,
Harriette and Santina, contradict Jack on other occasions.

Step 9: Who Should Have Been Believed?
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

The evidence also revises our opinion of the witnesses. In ProvSQL, ``|``
reads "given" (see :doc:`conditioning`): ``a | b`` is the event ``a``
conditioned on the event ``b``. Compute the reliability of each witness given
the scenario where Jack is the murderer, and given the one where Norah is.

.. raw:: html

   <details>
   <summary>Solution</summary>

.. code-block:: postgresql

    SELECT name, reliability,
           round(probability_evaluate(provenance() |
             (SELECT provenance() FROM scenario3 WHERE name = 'Jack')
           )::numeric, 3) AS if_jack,
           round(probability_evaluate(provenance() |
             (SELECT provenance() FROM scenario3 WHERE name = 'Norah')
           )::numeric, 3) AS if_norah
    FROM person
    ORDER BY name;

.. raw:: html

   </details>

This shows what each scenario requires us to believe:

* In both, Alaine is unreliable: she placed Sheri in the library. Daisey and
  Roman, who contradict each other, both become less credible.
* If Norah is the murderer, Edwin and Titus must be unreliable too, and
  Jack's own reliability falls from 0.9 to 0.178, because of the other
  witnesses who contradict him. The case against Norah rests on a witness
  whom it makes hard to believe.
* If Jack is the murderer, his score stays at 0.9, but it no longer matters:
  his statements are ignored.

Titus, the least reliable of the guests, was right about Norah all along.

Epilogue
--------

Confronted with these results, Jack confessed, and Norah was released.
ProvSQL did not prove his guilt: a probability of 0.896 is a reason to
investigate further, not to convict. It also depends on the assumptions made
along the way, such as a witness being either entirely reliable or not at
all.

To go further:

* **Which witness mattered most?** :doc:`Case study 2 <casestudy2>`
  introduces Shapley values.
* **How are the probabilities computed?** :doc:`Case study 1 <casestudy1>`
  compares the methods, and :doc:`case study 7 <casestudy7>` explains what
  makes a query easy or hard.
* **What else can conditioning do?** See :doc:`case study 8 <casestudy8>`.
