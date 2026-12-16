SET async_insert = 0;

DROP TABLE IF EXISTS check_pattern_inputs;
CREATE TABLE check_pattern_inputs
(
    a Int64,
    b Int64,
    d Int64,
    c Int64,
    small Int8,
    large UInt64,
    CONSTRAINT a_pos CHECK a > 0,
    CONSTRAINT c_pos CHECK c > 0,
    CONSTRAINT small_pos CHECK small > 0,
    CONSTRAINT large_pos CHECK large > 0,
    CONSTRAINT first_pair CHECK a < b,
    CONSTRAINT second_pair CHECK c < d,
    CONSTRAINT first_mod CHECK (a + 1) % (b + 1) != 3,
    CONSTRAINT second_mod CHECK (c + 1) % (d + 1) != 3,
    CONSTRAINT different_literal CHECK (c + 1) % (d + 1) != 6,
    CONSTRAINT repeated_input CHECK a + a != 7,
    CONSTRAINT distinct_inputs CHECK c + d != 7
) ENGINE = Memory;

-- The second pair occurs in the opposite order in the table header.
INSERT INTO check_pattern_inputs VALUES (1, 4, 9, 4, 1, 1);
INSERT INTO check_pattern_inputs VALUES (1, 4, 9, 0, 1, 1); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO check_pattern_inputs VALUES (1, 4, 9, 4, -1, 1); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO check_pattern_inputs VALUES (1, 4, 9, 4, 1, 0); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO check_pattern_inputs VALUES (1, 4, 3, 4, 1, 1); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO check_pattern_inputs VALUES (1, 4, 9, 2, 1, 1); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO check_pattern_inputs VALUES (1, 4, 9, 5, 1, 1); -- { serverError VIOLATED_CONSTRAINT }
INSERT INTO check_pattern_inputs VALUES (1, 4, 4, 3, 1, 1); -- { serverError VIOLATED_CONSTRAINT }

-- Recheck the second expression when the first can be compiled.
SET compile_expressions = 1, min_count_to_compile_expression = 1;
INSERT INTO check_pattern_inputs VALUES (3, 5, 8, 1, 2, 18446744073709551615);
INSERT INTO check_pattern_inputs VALUES (3, 5, 8, 2, 2, 1); -- { serverError VIOLATED_CONSTRAINT }
SELECT * FROM check_pattern_inputs ORDER BY a;
DROP TABLE check_pattern_inputs;
