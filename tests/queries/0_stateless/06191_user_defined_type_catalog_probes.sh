#!/usr/bin/env bash

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

set -euo pipefail

catalog=$(mktemp -d "${CLICKHOUSE_TMP}/udt-catalog-probes.XXXXXX")
trap 'rm -rf -- "${catalog:?}"' EXIT

${CLICKHOUSE_LOCAL} --path "$catalog" --query "CREATE TYPE Other AS UInt64"
files=("$catalog"/user_defined_types/type-*.sql)
test "${#files[@]}" -eq 1
test -f "${files[0]}"

long_value=$(printf '%0600d' 0)
${CLICKHOUSE_LOCAL} --path "$catalog" --query "CREATE TYPE Wide AS String CHECK VALUE != '${long_value}'"

${CLICKHOUSE_LOCAL} --path "$catalog" --multiquery <<'SQL'
    CREATE TYPE Sample AS Int64 CHECK VALUE > 0;
    CREATE TYPE sample AS String;
    CREATE TYPE `A$B` AS UInt64;
    SET use_index_for_in_with_subqueries = 1, use_index_for_in_with_subqueries_max_values = 0;

    -- Check the first and last keys, case sensitivity, quoting and duplicates.
    SELECT name, base_type FROM system.user_defined_types WHERE name IN
        (SELECT multiIf(number = 0, 'sample', number = 1, 'A$B', number >= 19999, 'Sample', toString(number)) FROM numbers(20001))
        ORDER BY name;
    SELECT count() FROM system.user_defined_types WHERE name IN (SELECT toString(number) FROM numbers(20000));
    -- A match with a long statement must not be reconstructed from its prefix.
    SELECT name, endsWith(create_query, concat(repeat('0', 600), char(39)))
        FROM system.user_defined_types WHERE name IN
        (SELECT if(number = 19999, 'Wide', toString(number)) FROM numbers(20000));
    SELECT name FROM system.user_defined_types WHERE name IN
        (SELECT if(number = 10000, 'Sample', toString(number)) FROM numbers(20000))
        SETTINGS max_rows_in_set = 10001, set_overflow_mode = 'break', max_threads = 1, max_block_size = 100;
    SELECT name FROM system.user_defined_types WHERE name IN
        (SELECT if(number = 19999, 'sample', toString(number)) FROM numbers(20000))
        SETTINGS max_bytes_before_external_set = 1;
SQL

# The statement cannot identify the original name. Decide by the filename, even if
# the incorrect name in the statement belongs to another type in the requested set.
printf '%s\n' 'CREATE TYPE Sample AS String' > "${files[0]}"
${CLICKHOUSE_LOCAL} --path "$catalog" --multiquery <<'SQL'
    SET use_index_for_in_with_subqueries = 1, use_index_for_in_with_subqueries_max_values = 0;
    SELECT name, base_type FROM system.user_defined_types WHERE name IN
        (SELECT if(number = 19999, 'Sample', toString(number)) FROM numbers(20000));
    SELECT name FROM system.user_defined_types WHERE name IN
        (SELECT if(number = 19999, 'Other', toString(number)) FROM numbers(20000)); -- { serverError CORRUPTED_DATA }
    SELECT count() FROM system.user_defined_types WHERE name IN
        (SELECT toString(number) FROM numbers(20000))
        SETTINGS use_index_for_in_with_subqueries_max_values = 10000; -- { serverError CORRUPTED_DATA }
SQL
