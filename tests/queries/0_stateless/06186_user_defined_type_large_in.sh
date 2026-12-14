#!/usr/bin/env bash

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

set -euo pipefail

catalog=$(mktemp -d "${CLICKHOUSE_TMP}/udt-large-in.XXXXXX")
trap 'rm -rf -- "${catalog:?}"' EXIT

${CLICKHOUSE_LOCAL} --path "$catalog" --query "CREATE TYPE Unrelated AS String"

# A full scan would read this mismatched file, even for an empty intersection.
files=("$catalog"/user_defined_types/type-*.sql)
test "${#files[@]}" -eq 1
test -f "${files[0]}"
printf '%s\n' 'CREATE TYPE Wrong AS UInt64' > "${files[0]}"
printf '%s\n' 'CREATE TYPE Legacy AS Int64' > "$catalog/user_defined_types/Legacy.sql"

${CLICKHOUSE_LOCAL} --path "$catalog" --multiquery <<'SQL'
    CREATE TYPE Sample AS UInt64;
    CREATE TYPE sample AS String;
    SET use_index_for_in_with_subqueries = 1, use_index_for_in_with_subqueries_max_values = 0;

    SELECT count() FROM system.user_defined_types WHERE name IN (SELECT toString(number) FROM numbers(10001));
    SELECT name, base_type FROM system.user_defined_types WHERE name IN
        (SELECT multiIf(number = 0, 'Legacy', number = 1, 'sample', number = 10000, 'Sample', toString(number)) FROM numbers(10001))
        ORDER BY name;
    SELECT name FROM system.user_defined_types WHERE name IN
        (SELECT if(number = 10000, 'Unrelated', toString(number)) FROM numbers(10001)); -- { serverError CORRUPTED_DATA }
    SELECT count() FROM system.user_defined_types WHERE name IN
        (SELECT toString(number) FROM numbers(10001))
        SETTINGS use_index_for_in_with_subqueries_max_values = 10000; -- { serverError CORRUPTED_DATA }
SQL
