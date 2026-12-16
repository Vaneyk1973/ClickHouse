SET async_insert = 0;

DROP TABLE IF EXISTS mixed_checks;
CREATE TABLE mixed_checks
(
    payload String,
    lo Int64,
    hi Int64,
    value Nullable(Int64),
    CONSTRAINT positive CHECK lo > 0,
    CONSTRAINT constant_true CHECK 1,
    CONSTRAINT ordered CHECK hi > lo,
    CONSTRAINT repeated CHECK lo > 0,
    CONSTRAINT inside CHECK value BETWEEN lo AND hi
) ENGINE = Memory;

-- The two checks on `lo` share a result name. The other checks need the
-- original inputs even after the shared block has changed column order.
INSERT INTO mixed_checks VALUES ('a', 1, 4, 2), ('b', 5, 6, 6);
INSERT INTO mixed_checks VALUES ('bad', 0, 4, 2); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO mixed_checks VALUES ('bad', 3, 2, 2); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO mixed_checks VALUES ('bad', 1, 4, 5); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO mixed_checks VALUES ('bad', 1, 4, NULL); -- { serverError VIOLATED_CONSTRAINT }
SELECT * FROM mixed_checks ORDER BY lo;
DROP TABLE mixed_checks;

-- A constant expression still has one result per input row.
DROP TABLE IF EXISTS constant_check;
CREATE TABLE constant_check
(
    x UInt8,
    CONSTRAINT enabled CHECK x,
    CONSTRAINT never CHECK 0
) ENGINE = Memory;
INSERT INTO constant_check VALUES (1), (1); -- { serverError VIOLATED_CONSTRAINT }
SELECT count() FROM constant_check;
DROP TABLE constant_check;

-- A two-input result must still be checked against a conflicting physical column.
DROP TABLE IF EXISTS mixed_collision;
CREATE TABLE mixed_collision
(
    x Int64,
    y Int64,
    `greater(y, x)` String,
    CONSTRAINT valid CHECK x > 0,
    CONSTRAINT ordered CHECK y > x
) ENGINE = Memory;
INSERT INTO mixed_collision VALUES (1, 2, 'conflict'); -- { serverError AMBIGUOUS_COLUMN_NAME }
SELECT count() FROM mixed_collision;
DROP TABLE mixed_collision;
