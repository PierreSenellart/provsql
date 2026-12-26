\set ECHO none
\pset format unaligned
SET search_path TO provsql_test,provsql;

-- provenance() in UPDATE and DELETE while updates are tracked: it is the
-- provenance of the row before the statement, and the statement is recorded
-- as it is with the provsql column.

CREATE TABLE pdt(id int, p float);
INSERT INTO pdt VALUES (1), (2), (3);
SELECT add_provenance('pdt');
DO $$ BEGIN PERFORM set_prob(provenance(), 0.5) FROM pdt; END $$;

CREATE FUNCTION pdt_state() RETURNS TABLE(id int, p numeric, prob numeric, gate text)
LANGUAGE plpgsql AS $$
BEGIN
  CREATE TEMP TABLE pdt_tmp ON COMMIT DROP AS
    SELECT t.id, round(t.p::numeric, 4) AS p,
           round(probability_evaluate(provenance())::numeric, 4) AS prob,
           get_gate_type(provenance())::text AS gate FROM pdt t;
  PERFORM remove_provenance('pdt_tmp');
  RETURN QUERY SELECT * FROM pdt_tmp ORDER BY 1, 3, 2;
  DROP TABLE pdt_tmp;
END $$;

SET provsql.update_provenance = on;

-- The old version of row 1 stays, with probability 0
UPDATE pdt SET p = probability_evaluate(provenance()) WHERE id = 1;
SELECT * FROM pdt_state();

-- The new version of row 2 has the new input
UPDATE pdt SET provsql = replace_input(provenance(), 0.8) WHERE id = 2;
SELECT * FROM pdt_state();

-- Current versions only: those deleted already have probability 0
DELETE FROM pdt WHERE id < 3 AND probability_evaluate(provenance()) > 0;
SELECT * FROM pdt_state();

-- Undoing this deletion
CREATE TABLE pdt_undo AS
  SELECT undo(provenance()) AS tok FROM update_provenance
  WHERE query LIKE 'DELETE FROM pdt WHERE id < 3%';
SELECT * FROM pdt_state();

SET provsql.update_provenance = off;
DROP TABLE pdt, pdt_undo;
DROP FUNCTION pdt_state();
