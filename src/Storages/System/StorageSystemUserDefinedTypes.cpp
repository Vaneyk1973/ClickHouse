#include <Storages/System/StorageSystemUserDefinedTypes.h>

#include <Access/Common/AccessFlags.h>
#include <Columns/IColumn.h>
#include <DataTypes/DataTypeString.h>
#include <Interpreters/Context.h>
#include <Interpreters/UserDefinedTypeCatalog.h>
#include <Interpreters/formatWithPossiblyHidingSecrets.h>
#include <Parsers/ASTCreateTypeQuery.h>
#include <Storages/System/SystemTableSourceRegistry.h>

namespace DB
{

ColumnsDescription StorageSystemUserDefinedTypes::getColumnsDescription()
{
    return {
        {"name", make_intrusive<DataTypeString>(), "Server-wide name of the column type."},
        {"base_type", make_intrusive<DataTypeString>(), "ClickHouse data type used for new columns."},
        {"create_query", make_intrusive<DataTypeString>(), "SQL that recreates the current type definition, including its checks."},
    };
}

void StorageSystemUserDefinedTypes::fillData(MutableColumns & res_columns, ContextPtr context, const ActionsDAG::Node *, std::vector<UInt8>) const
{
    context->checkAccess(AccessType::SHOW_TYPES);
    for (const auto & ast : context->getUserDefinedTypeCatalog().getAllDefinitions())
    {
        const auto & type = ast->as<const ASTCreateTypeQuery &>();
        res_columns[0]->insert(type.name);
        res_columns[1]->insert(type.base_type);
        res_columns[2]->insert(format({context, type}));
    }
}

}

namespace DB { REGISTER_SYSTEM_TABLE_SOURCE(StorageSystemUserDefinedTypes) }
