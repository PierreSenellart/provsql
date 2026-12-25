Data Modification Tracking
===========================

ProvSQL can track the provenance of data-modification operations –
``INSERT``, ``UPDATE``, and ``DELETE`` – when run on provenance-enabled
tables :cite:`DBLP:conf/sigmod/BourhisDM20`.

.. note::

   Data modification tracking requires **PostgreSQL ≥ 14**.

Enabling Update Provenance
---------------------------

Update-provenance tracking is disabled by default. Enable it for a session:

.. code-block:: postgresql

    SET provsql.update_provenance = on;

Or permanently in ``postgresql.conf``:

.. code-block:: ini

    provsql.update_provenance = on

INSERT
-------

Inserting a row into a provenance-enabled table always creates a new
``input`` gate for that row. When ``update_provenance`` is enabled, the
statement additionally creates an ``update`` gate, logged in the
``update_provenance`` table, that is multiplied into each inserted
row's provenance -- so the insertion as a whole can later be undone:

.. code-block:: sql

    INSERT INTO employees(name, dept)
    VALUES ('Alice', 'R&D');

    -- The new row already has a provenance token
    SELECT name, provenance() FROM employees WHERE name = 'Alice';

DELETE
-------

Deleting a row does not remove it from the table: its provenance is
changed to mark the deletion, allowing hypothetical reasoning. The
:sqlfunc:`undo` mechanism (see below) relies on this.

.. code-block:: sql

    DELETE FROM employees WHERE name = 'Alice';

UPDATE
-------

An ``UPDATE`` is modelled as a ``DELETE`` followed by an ``INSERT``. The
new row gets a fresh provenance token; the old token continues to exist in
the circuit.

.. code-block:: sql

    UPDATE employees SET dept = 'Sales' WHERE name = 'Bob';

Undoing Updates
----------------

ProvSQL provides an :sqlfunc:`undo` function that rolls back the
provenance effects of a specific logged modification. Every
provenance-enabled DML statement is recorded in the ``update_provenance``
table; pass the provenance of its row to :sqlfunc:`undo` to reverse its effect:

.. code-block:: sql

    CREATE TABLE t(id INT PRIMARY KEY);
    SELECT add_provenance('t');

    INSERT INTO t VALUES (1), (2), (3);
    DELETE FROM t WHERE id = 3;

    -- Row 3's provenance is now zeroed; undo the DELETE to restore it
    SELECT undo(provenance())
    FROM update_provenance
    WHERE query = 'DELETE FROM t WHERE id = 3;';

Transactions
-------------

The statements of one transaction share a **transaction** gate
(:sqlfunc:`transaction_token`), logged in ``update_provenance`` with
``query_type = 'TRANSACTION'`` (and no ``query`` text); the ``tx_token``
column of each statement's row names it. :sqlfunc:`undo` reverses a
single statement or a whole transaction:

.. code-block:: sql

    BEGIN;
    DELETE FROM t WHERE id = 1;
    UPDATE t SET v = 'B' WHERE id = 2;
    COMMIT;

    -- Reverse the whole transaction, both statements at once
    SELECT undo(provenance())
    FROM update_provenance
    WHERE query_type = 'TRANSACTION'
    ORDER BY ts DESC LIMIT plain(1);

``update_provenance`` is itself provenance-tracked, hence ``plain()``: an
ordinary ``LIMIT 1`` would keep every transaction as a candidate (see
:ref:`plain-sql`).

``ts`` and the start of ``valid_time`` are the **commit** time. A
transaction that rolls back leaves no trace, log rows included, whereas
:sqlfunc:`undo` keeps the modification in the history and records its
reversal.

Privileges
-----------

Tracking works for all users who may modify a table, whether or not they
own it. In ``update_provenance``, users only see their own statements, and
only these can they :sqlfunc:`undo`; superusers see, and can undo, those of
everyone. Undoing also requires the ``SELECT`` and ``UPDATE`` privileges on
the tables that were modified: a table without them is left unchanged, with
a warning.

Limitations
------------

Update tracking is still experimental, both in the operations it
supports and in performance.

Under ``READ COMMITTED``, a ``DELETE`` blocked on a row that a concurrent
transaction deletes affects zero rows once that transaction commits, but
is still logged. Under ``REPEATABLE READ`` it gets a serialization
failure instead.
