#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <variant>

#include <Common/SharedMutex.h>
#include <Common/VectorWithMemoryTracking.h>
#include <Interpreters/Context_fwd.h>
#include <Parsers/IAST_fwd.h>


namespace DB
{

class ASTCreateTypeQuery;
class Set;

/// Server-wide definitions expanded to built-in types by `CREATE TABLE`.
class UserDefinedTypeCatalog
{
public:
    explicit UserDefinedTypeCatalog(const String & data_path);

    void create(const ASTCreateTypeQuery & query, const ContextPtr & context, bool fsync_metadata);
    void drop(const String & name, bool if_exists, bool fsync_metadata);

    /// Returns a freshly parsed `ASTCreateTypeQuery` or null if the name is absent.
    [[nodiscard]] ASTPtr tryGetDefinition(const String & name) const;

    /// A short list allows point lookups. A large set can be matched against the directory without copying its keys.
    using NameFilter = std::variant<std::monostate, VectorWithMemoryTracking<String>, std::shared_ptr<const Set>>;

    /// Visit one snapshot of the requested names, or the whole catalog for `std::monostate`.
    /// The second argument estimates total SQL bytes for the captured files, or zero for a direct lookup.
    /// Legacy files require a live directory check. The visitor must not re-enter the catalog.
    void forEachDefinition(
        const NameFilter & filter,
        const ContextPtr & context,
        const std::function<void(const ASTCreateTypeQuery &, size_t)> & visit) const;

private:
    const std::filesystem::path directory;
    mutable SharedMutex mutex;
    /// Protected by `mutex`. Advance after publishing a DDL change, before a directory sync can fail.
    UInt64 metadata_version = 0;
    bool directory_entry_synced = false;
};

}
