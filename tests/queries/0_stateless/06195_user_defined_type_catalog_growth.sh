#!/usr/bin/env bash

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

set -euo pipefail

catalog=$(mktemp -d "${CLICKHOUSE_TMP}/udt-growth.XXXXXX")
trap 'rm -rf -- "${catalog:?}"' EXIT

${CLICKHOUSE_LOCAL} --path "$catalog" --query "CREATE TYPE WideTail AS UInt64"
files=("$catalog"/user_defined_types/type-*.sql)
test "${#files[@]}" -eq 1
test -f "${files[0]}"

# A long comment isolates the cost of reading SQL from that of parsing a
# large literal. The final check must survive both ways of reading the file.
printf 'CREATE TYPE WideTail AS UInt64 /*%*s*/ CHECK VALUE != 42\n' "$((9 * 1024 * 1024))" '' > "${files[0]}"

# Keeping the previous 8 MiB buffer during the last allocation would exceed this limit.
${CLICKHOUSE_LOCAL} --path "$catalog" --max_threads=1 --max_untracked_memory=0 --multiquery <<'SQL'
    SELECT create_query FROM system.user_defined_types
        SETTINGS max_memory_usage = '14Mi';

    SELECT create_query FROM system.user_defined_types
        WHERE name IN (SELECT if(number = 0, 'WideTail', toString(number)) FROM numbers(20000))
        SETTINGS max_memory_usage = '14Mi', use_index_for_in_with_subqueries = 1, use_index_for_in_with_subqueries_max_values = 0;
SQL
