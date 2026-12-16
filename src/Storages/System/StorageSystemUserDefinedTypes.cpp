#include <Storages/System/StorageSystemUserDefinedTypes.h>

#include <Access/Common/AccessFlags.h>
#include <Columns/ColumnConst.h>
#include <Columns/ColumnSet.h>
#include <Columns/ColumnString.h>
#include <Columns/IColumn.h>
#include <Common/BitHelpers.h>
#include <Common/assert_cast.h>
#include <Common/typeid_cast.h>
#include <Core/Defines.h>
#include <Core/Settings.h>
#include <DataTypes/DataTypeString.h>
#include <Functions/IFunction.h>
#include <Interpreters/Context.h>
#include <Interpreters/PreparedSets.h>
#include <Interpreters/Set.h>
#include <Interpreters/UserDefinedTypeCatalog.h>
#include <Interpreters/formatWithPossiblyHidingSecrets.h>
#include <Parsers/ASTCreateTypeQuery.h>
#include <Storages/System/SystemTableSourceRegistry.h>
#include <Storages/System/extractTablesFilter.h>

namespace DB
{

namespace Setting
{
    extern const SettingsBool use_index_for_in_with_subqueries;
    extern const SettingsUInt64 use_index_for_in_with_subqueries_max_values;
}

namespace
{

FutureSetPtr getNameSet(const ActionsDAG::Node & predicate)
{
    if (predicate.type != ActionsDAG::ActionType::FUNCTION || !predicate.function_base
        || predicate.function_base->getName() != "in" || predicate.children.size() != 2)
        return nullptr;

    const auto * key = predicate.children[0]->getWithoutAlias();
    const auto & values = predicate.children[1]->getWithoutAlias()->column;
    if (key->type != ActionsDAG::ActionType::INPUT || key->result_name != "name" || !values)
        return nullptr;
    const auto * column = checkAndGetColumn<const ColumnSet>(&values->getDataColumn());
    return column ? column->getData() : nullptr;
}

UserDefinedTypeCatalog::NameFilter getRequestedNames(const ActionsDAG::Node * predicate, const ContextPtr & context)
{
    if (!predicate)
        return {};

    /// ReadFromSystemOneBlock has already built the set. Keeping explicit elements during
    /// the build would duplicate even a large subquery just to discover that we cannot use it.
    if (const auto future = getNameSet(*predicate->getWithoutAlias()))
    {
        const auto & settings = context->getSettingsRef();
        if (future->isMutableDuringQuery()
            || (!settings[Setting::use_index_for_in_with_subqueries] && typeid_cast<const FutureSetFromSubquery *>(future.get())))
            return {};

        const auto set = future->get();
        if (!set)
            return {};

        /// Other types may need a cast. Leave those to the general predicate analysis below.
        const auto & types = set->getDataTypes();
        if (types.size() == 1 && isString(types.front()))
        {
            const auto count = set->getTotalRowCount();
            if (const size_t limit = settings[Setting::use_index_for_in_with_subqueries_max_values]; limit && count > limit)
                return {};
            if (count > MAX_NAMES_IN_TABLE_FILTER)
                return set;

            /// Bound the copy even for a handful of very long strings.
            constexpr size_t max_name_bytes = 1 << 20;
            VectorWithMemoryTracking<String> names;
            names.reserve(count);
            const bool complete = set->tryForEachStringKey(max_name_bytes, [&](std::string_view key)
            {
                names.emplace_back(key);
                return true;
            });
            if (!complete)
                return {};
            return names;
        }
    }

    auto filter = extractTablesFilter(predicate, "name", context);
    if (filter.kind == TablesFilter::Kind::Like && filter.pattern.find_first_of("%_\\") == String::npos)
        return VectorWithMemoryTracking<String>{filter.pattern};
    if (filter.names)
        return VectorWithMemoryTracking<String>(filter.names->begin(), filter.names->end());
    return {};
}

}

ColumnsDescription StorageSystemUserDefinedTypes::getColumnsDescription()
{
    return {
        {"name", make_intrusive<DataTypeString>(), "Server-wide name of the column type."},
        {"base_type", make_intrusive<DataTypeString>(), "ClickHouse data type used for new columns."},
        {"create_query", make_intrusive<DataTypeString>(), "SQL that recreates the current type definition, including its checks."},
    };
}

Block StorageSystemUserDefinedTypes::getFilterSampleBlock() const
{
    return {{{}, make_intrusive<DataTypeString>(), "name"}};
}

void StorageSystemUserDefinedTypes::fillData(
    MutableColumns & res_columns, ContextPtr context, const ActionsDAG::Node * predicate, std::vector<UInt8> columns_mask) const
{
    context->checkAccess(AccessType::SHOW_TYPES);
    const auto names = getRequestedNames(predicate, context);
    context->getUserDefinedTypeCatalog().forEachDefinition(names, context, [&](const ASTCreateTypeQuery & type, size_t sql_bytes)
    {
        size_t index = 0;
        if (columns_mask[0])
            res_columns[index++]->insertData(type.name.data(), type.name.size());
        if (columns_mask[1])
            res_columns[index++]->insertData(type.base_type.data(), type.base_type.size());
        if (columns_mask[2])
        {
            auto & column = assert_cast<ColumnString &>(*res_columns[index]);
            auto & chars = column.getChars();
            const auto sql = format({context, type});
            const size_t next_size = chars.size() + sql.size();
            /// Quoting and masking can change the length. Only use the estimate to
            /// cap a large allocation that the next row would trigger anyway.
            /// Compare the actual padded allocation sizes used by `ColumnString`.
            constexpr size_t padding = ColumnString::Chars::pad_left + ColumnString::Chars::pad_right;
            if (next_size >= DBMS_DEFAULT_BUFFER_SIZE && next_size > chars.capacity() && next_size <= sql_bytes
                && sql_bytes + padding < roundUpToPowerOfTwoOrZero(next_size + padding))
                chars.reserve_exact(sql_bytes);
            column.insertData(sql.data(), sql.size());
        }
    });
}

}

namespace DB { REGISTER_SYSTEM_TABLE_SOURCE(StorageSystemUserDefinedTypes) }
