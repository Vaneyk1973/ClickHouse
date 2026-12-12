#include <Interpreters/UserDefinedTypeCatalog.h>

#include <algorithm>
#include <optional>
#include <string_view>

#include <Common/Exception.h>
#include <Common/SipHash.h>
#include <Common/StringUtils.h>
#include <Common/atomicRename.h>
#include <Common/escapeForFileName.h>
#include <Common/filesystemHelpers.h>
#include <Common/quoteString.h>
#include <DataTypes/DataTypeFactory.h>
#include <Disks/LocalDirectorySyncGuard.h>
#include <IO/ReadBufferFromFile.h>
#include <IO/ReadHelpers.h>
#include <IO/WriteBufferFromFile.h>
#include <IO/WriteHelpers.h>
#include <Interpreters/validateUserDefinedTypeCheck.h>
#include <Parsers/ASTColumnDeclaration.h>
#include <Parsers/ASTCreateTypeQuery.h>
#include <Parsers/ASTDataType.h>
#include <Parsers/ParserCreateQuery.h>
#include <Parsers/ParserCreateTypeQuery.h>
#include <Parsers/parseQuery.h>


namespace fs = std::filesystem;

namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int CORRUPTED_DATA;
    extern const int UNKNOWN_TYPE;
}

namespace
{

void validateBaseType(const ASTCreateTypeQuery & query)
{
    const auto & base_type = query.base_type;
    if (base_type != "Int64" && base_type != "UInt64" && base_type != "String")
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "User-defined type {} must have base type Int64, UInt64, or String", backQuote(query.name));
}

bool canUseAsColumnType(const String & name)
{
    /// `ASTDataType` prints the name unquoted. A leading dollar tag can consume later tokens as a heredoc.
    if (!std::ranges::all_of(name, [](char c) { return isWordCharASCII(c) || c == '$'; })
        || (name.starts_with('$') && name.find('$', 1) != String::npos))
        return false;

    const String declaration = "x " + name;
    const char * begin = declaration.data();
    String parse_error;
    ParserColumnDeclaration parser{true, true};
    auto ast = tryParseQuery(parser, begin, declaration.data() + declaration.size(), parse_error, false, "column declaration", false, 0, 0, 0, true);
    auto type = ast ? ast->as<ASTColumnDeclaration &>().getType() : nullptr;
    const auto * data_type = type ? type->as<ASTDataType>() : nullptr;
    return data_type && data_type->name == name;
}

void validateName(const String & name)
{
    if (!canUseAsColumnType(name))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Invalid user-defined type name {}", backQuote(name));

    const auto builtin_names = DataTypeFactory::instance().getAllRegisteredNames();
    if (std::ranges::any_of(builtin_names, [&](const auto & builtin) { return equalsCaseInsensitive(builtin, name); }))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "User-defined type {} conflicts with a built-in type or alias", backQuote(name));
}

struct DefinitionFile
{
    fs::path path;
    ASTPtr query;
};

/// The lowercase hash distinguishes SQL names on a case-insensitive filesystem.
/// The hyphen cannot occur in a legacy stem.
constexpr std::string_view hashed_prefix = "type-";

fs::path hashedDefinitionPath(const fs::path & directory, const String & name)
{
    return directory / (String(hashed_prefix) + sipHash128String(name) + ".sql");
}

fs::path legacyDefinitionPath(const fs::path & directory, const String & name)
{
    return directory / (escapeForFileName(name) + ".sql");
}

bool isHashedDefinitionStem(std::string_view stem)
{
    if (!stem.starts_with(hashed_prefix))
        return false;
    stem.remove_prefix(hashed_prefix.size());
    return stem.size() == 32 && std::ranges::all_of(stem, [](char c) { return isNumericASCII(c) || (c >= 'a' && c <= 'f'); });
}

[[noreturn]] void throwDefinitionNameMismatch(const fs::path & path, const String & stored_name)
{
    throw Exception(ErrorCodes::CORRUPTED_DATA, "Type name {} does not match its metadata file {}", backQuote(stored_name), path.string());
}

ASTPtr readDefinition(const fs::path & path)
{
    ReadBufferFromFile in(path.string());
    String statement;
    readStringUntilEOF(statement, in);
    ParserCreateTypeQuery parser;
    return parseQuery(parser, statement, "in file " + path.string(), 0, 0, 0);
}

bool isLegacyAlias(const fs::path & path, const String & name, const String & stored_name)
{
    if (!equalsCaseInsensitive(name, stored_name))
        return false;
    const auto stored_path = legacyDefinitionPath(path.parent_path(), stored_name);
    return fs::exists(stored_path) && fs::equivalent(stored_path, path);
}

DefinitionFile findDefinition(const fs::path & directory, const String & name)
{
    const auto hashed_path = hashedDefinitionPath(directory, name);
    const bool legacy = !fs::exists(hashed_path);
    const auto path = legacy ? legacyDefinitionPath(directory, name) : hashed_path;
    if (legacy && !existsOrFileNameTooLong([&] { return fs::exists(path); }))
        return {hashed_path, {}};

    auto ast = readDefinition(path);
    const auto & stored_name = ast->as<const ASTCreateTypeQuery &>().name;
    if (stored_name == name)
        return {path, std::move(ast)};

    /// A legacy file can be reached by another spelling. Only its stored name owns it.
    if (legacy && isLegacyAlias(path, name, stored_name))
        return {hashed_path, {}};
    throwDefinitionNameMismatch(path, stored_name);
}

void syncCatalogAfterChange(LocalDirectorySyncGuard & directory_sync, const String & name, const char * current_state)
{
    try
    {
        directory_sync.sync();
    }
    catch (Exception & e)
    {
        e.addMessage("User-defined type {} {} on this server. Its state after a restart is uncertain", backQuote(name), current_state);
        throw;
    }
}

}

UserDefinedTypeCatalog::UserDefinedTypeCatalog(const String & data_path)
    : directory(fs::path(data_path) / "user_defined_types")
{
}

void UserDefinedTypeCatalog::create(const ASTCreateTypeQuery & query, const ContextPtr & context, bool fsync_metadata)
{
    validateName(query.name);
    validateBaseType(query);
    validateUserDefinedTypeChecks(query, context);

    auto normalized = query;
    normalized.or_replace = false;
    const auto create_statement = normalized.formatWithSecretsOneLine();
    std::lock_guard lock(mutex);
    const auto [file_path, existing_query] = findDefinition(directory, query.name);
    if (!query.or_replace && existing_query)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "User-defined type {} already exists", backQuote(query.name));

    /// The first create may have had `fsync_metadata` disabled. Sync the directory entry on the first durable write.
    std::optional<LocalDirectorySyncGuard> parent_sync;
    if (fsync_metadata && !directory_entry_synced)
        parent_sync.emplace(directory.parent_path().string());
    fs::create_directory(directory);
    if (parent_sync)
    {
        parent_sync->sync();
        directory_entry_synced = true;
    }

    const auto temporary_path = file_path.string() + ".tmp";
    try
    {
        WriteBufferFromFile out(temporary_path, create_statement.size() + 1);
        writeString(create_statement, out);
        writeChar('\n', out);
        if (fsync_metadata)
            out.sync();
        out.close();

        std::optional<LocalDirectorySyncGuard> directory_sync;
        if (fsync_metadata)
            directory_sync.emplace(directory.string());
        if (query.or_replace)
            fs::rename(temporary_path, file_path);
        else
            renameNoReplace(temporary_path, file_path.string());
        if (directory_sync)
            syncCatalogAfterChange(*directory_sync, query.name, "has the new definition");
    }
    catch (...)
    {
        std::error_code ignored;
        fs::remove(temporary_path, ignored);
        throw;
    }
}

void UserDefinedTypeCatalog::drop(const String & name, bool if_exists, bool fsync_metadata)
{
    std::lock_guard lock(mutex);
    const auto [path, query] = findDefinition(directory, name);
    if (!query)
    {
        if (!if_exists)
            throw Exception(ErrorCodes::UNKNOWN_TYPE, "User-defined type {} doesn't exist", backQuote(name));
        /// A previous drop may have unlinked the file and then failed to sync the directory.
        if (!fsync_metadata || !fs::exists(directory))
            return;
    }
    std::optional<LocalDirectorySyncGuard> directory_sync;
    if (fsync_metadata)
        directory_sync.emplace(directory.string());
    if (query && !fs::remove(path) && !if_exists)
        throw Exception(ErrorCodes::UNKNOWN_TYPE, "User-defined type {} doesn't exist", backQuote(name));
    if (directory_sync)
        syncCatalogAfterChange(*directory_sync, name, "is absent");
}

ASTPtr UserDefinedTypeCatalog::tryGetDefinition(const String & name) const
{
    std::lock_guard lock(mutex);
    return tryGetDefinitionUnlocked(name);
}

ASTPtr UserDefinedTypeCatalog::tryGetDefinitionUnlocked(const String & name) const
{
    auto file = findDefinition(directory, name);
    if (file.query)
        validateBaseType(file.query->as<const ASTCreateTypeQuery &>());
    return std::move(file.query);
}

ASTs UserDefinedTypeCatalog::getDefinitions(const NameSet * names) const
{
    std::lock_guard lock(mutex);
    ASTs definitions;
    if (names)
    {
        for (const auto & name : *names)
            if (auto ast = tryGetDefinitionUnlocked(name))
                definitions.push_back(std::move(ast));
        return definitions;
    }

    if (!fs::exists(directory))
        return definitions;

    NameSet listed_legacy_names;
    for (const auto & entry : fs::directory_iterator(directory))
    {
        const auto & path = entry.path();
        if (path.extension() != ".sql" || !entry.is_regular_file())
            continue;

        const auto stem = path.stem().string();
        const bool hashed = isHashedDefinitionStem(stem);
        const auto legacy_name = hashed ? String{} : unescapeForFileName(stem);
        if (!hashed && escapeForFileName(legacy_name) != stem)
            continue;

        auto ast = readDefinition(path);
        const auto & query = ast->as<const ASTCreateTypeQuery &>();
        const auto hashed_path = hashedDefinitionPath(directory, query.name);
        if (hashed)
        {
            if (path != hashed_path)
                throwDefinitionNameMismatch(path, query.name);
        }
        else
        {
            if (legacy_name != query.name && !isLegacyAlias(path, legacy_name, query.name))
                throwDefinitionNameMismatch(path, query.name);
            /// Use the stored name for hashed precedence and deduplication even if the directory spells it differently.
            if (fs::exists(hashed_path) || !listed_legacy_names.insert(query.name).second)
                continue;
        }
        validateBaseType(query);
        definitions.push_back(std::move(ast));
    }
    return definitions;
}

}
