#!/usr/bin/env bash

CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

set -euo pipefail

work_dir=$(mktemp -d "${CLICKHOUSE_TMP}/udt-tail.XXXXXX")
trap 'rm -rf -- "${work_dir:?}"' EXIT

# Every definition matches. Count bytes rather than timings so that a second
# read of the prefix is visible even on a completely warm filesystem.
for size in 512 513 4097; do
    catalog="$work_dir/$size"
    for i in {0..31}; do
        printf -v ddl "CREATE TYPE UdtTail%02d AS String CHECK VALUE != '" "$i"
        # Reserve one byte each for the closing quote and the stored newline.
        printf "%s%0*d';\n" "$ddl" "$((size - ${#ddl} - 2))" 0
    done > "$work_dir/create.sql"
    ${CLICKHOUSE_LOCAL} --path "$catalog" --queries-file "$work_dir/create.sql"

    ${CLICKHOUSE_LOCAL} --path "$catalog" --print-profile-events --profile-events-delay-ms=-1 --query "
        SELECT count(), min(length(create_query) + 1), max(length(create_query) + 1)
        FROM system.user_defined_types
        WHERE name IN (SELECT if(number < 32, concat('UdtTail', leftPad(toString(number), 2, '0')), toString(number))
                       FROM numbers(20000))
        SETTINGS use_index_for_in_with_subqueries = 1, use_index_for_in_with_subqueries_max_values = 0, max_threads = 1
    " 2> "$work_dir/events"
    awk '/ReadBufferFromFileDescriptorReadBytes:/ { bytes += $(NF-1) } END { print bytes+0 }' "$work_dir/events"
done
