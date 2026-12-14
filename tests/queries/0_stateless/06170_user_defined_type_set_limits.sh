#!/usr/bin/env bash

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

set -euo pipefail

${CLICKHOUSE_LOCAL} --multiquery <<'SQL'
    CREATE TYPE Sample AS UInt64;
    CREATE TYPE sample AS String;
    CREATE TYPE SampleA AS Int64;
    CREATE TYPE Sample_ AS String;
    SET use_index_for_in_with_subqueries = 1, use_index_for_in_with_subqueries_max_values = 0;

    -- The limits only apply to selecting files. An element outside the limit must still match.
    SELECT name FROM system.user_defined_types
        WHERE name IN (SELECT if(number = 10000, 'Sample', toString(number)) FROM numbers(10001));
    SELECT name FROM system.user_defined_types
        WHERE name IN (SELECT arrayJoin(['absent', 'sample', 'Sample'])) ORDER BY name
        SETTINGS use_index_for_in_with_subqueries_max_values = 1;
    SELECT name FROM system.user_defined_types
        WHERE name IN (SELECT arrayJoin(['absent', 'SampleA'])) SETTINGS max_bytes_before_external_set = 1;
    SELECT name FROM system.user_defined_types
        WHERE name IN (SELECT arrayJoin([NULL, 'Sample', 'Sample'])) SETTINGS transform_null_in = 1;
    SELECT name FROM system.user_defined_types
        WHERE name NOT IN (SELECT arrayJoin(['sample', 'Sample'])) ORDER BY name;
    SELECT name FROM system.user_defined_types WHERE name LIKE 'Sample_' ORDER BY name;
    SELECT name FROM system.user_defined_types WHERE name LIKE 'Sample|_' ESCAPE '|';
SQL
