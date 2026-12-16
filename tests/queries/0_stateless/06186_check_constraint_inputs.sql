SET async_insert = 0;

DROP TABLE IF EXISTS checked_inputs;
CREATE TABLE checked_inputs
(
    payload String,
    a Int64,
    b Nullable(Int64),
    c LowCardinality(String),
    CONSTRAINT nonempty CHECK notEmpty(c),
    CONSTRAINT positive CHECK a > 0,
    CONSTRAINT bounded CHECK a < 10,
    CONSTRAINT present CHECK b > 0
) ENGINE = Memory;

INSERT INTO checked_inputs VALUES ('one', 1, 2, 'x'), ('two', 9, 3, 'y');
INSERT INTO checked_inputs VALUES ('bad', 1, 2, ''); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO checked_inputs VALUES ('bad', 0, 2, 'x'); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO checked_inputs VALUES ('bad', 10, 2, 'x'); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO checked_inputs VALUES ('bad', 1, NULL, 'x'); -- { serverError VIOLATED_CONSTRAINT }
SELECT * FROM checked_inputs ORDER BY a;
DROP TABLE checked_inputs;

-- A result with the same name as a physical column must still trigger the block structure check.
DROP TABLE IF EXISTS checked_collision;
CREATE TABLE checked_collision
(
    x Int64,
    y Int64,
    `greater(x, 0)` String,
    CONSTRAINT first_check CHECK x > 0,
    CONSTRAINT second_check CHECK y > 0
) ENGINE = Memory;
INSERT INTO checked_collision VALUES (1, 2, 'shadow'); -- { serverError AMBIGUOUS_COLUMN_NAME }
SELECT count() FROM checked_collision;
DROP TABLE checked_collision;
