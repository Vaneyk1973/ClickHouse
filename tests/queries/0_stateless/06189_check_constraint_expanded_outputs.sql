SET async_insert = 0;

-- `untuple(t)` produces two tuple elements. The existing result lookup
-- resolves its original expression name to the physical column below.
DROP TABLE IF EXISTS expanded_checks;
CREATE TABLE expanded_checks
(
    x UInt8,
    t Tuple(UInt8, UInt8),
    `untuple(t)` UInt8,
    CONSTRAINT positive CHECK x > 0,
    CONSTRAINT expanded CHECK untuple(t)
) ENGINE = Memory;

INSERT INTO expanded_checks VALUES (1, (1, 1), 1);
INSERT INTO expanded_checks VALUES (1, (1, 1), 0); -- { serverError VIOLATED_CONSTRAINT }
SELECT count(), sum(`untuple(t)`) FROM expanded_checks;
DROP TABLE expanded_checks;
