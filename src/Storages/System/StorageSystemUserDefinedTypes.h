#pragma once

#include <Storages/System/IStorageSystemOneBlock.h>

namespace DB
{

class StorageSystemUserDefinedTypes final : public IStorageSystemOneBlock
{
public:
    using IStorageSystemOneBlock::IStorageSystemOneBlock;

    std::string getName() const override { return "SystemUserDefinedTypes"; }
    static ColumnsDescription getColumnsDescription();

protected:
    void fillData(MutableColumns & res_columns, ContextPtr context, const ActionsDAG::Node *, std::vector<UInt8>) const override;
};

}
