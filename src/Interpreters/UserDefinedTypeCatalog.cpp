#include <Interpreters/UserDefinedTypeCatalog.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <lz4.h>
#include <unistd.h>

#include <base/scope_guard.h>
#include <Common/CurrentMetrics.h>
#include <Common/Exception.h>
#include <Common/HashTable/HashSet.h>
#include <Common/Hex.h>
#include <Common/ProfileEvents.h>
#include <Common/SharedLockGuard.h>
#include <Common/SipHash.h>
#include <Common/Stopwatch.h>
#include <Common/StringUtils.h>
#include <Common/StringWithMemoryTracking.h>
#include <Common/UnorderedSetWithMemoryTracking.h>
#include <Common/VectorWithMemoryTracking.h>
#include <Common/atomicRename.h>
#include <Common/escapeForFileName.h>
#include <Common/filesystemHelpers.h>
#include <Common/quoteString.h>
#include <Core/Defines.h>
#include <DataTypes/DataTypeFactory.h>
#include <Disks/LocalDirectorySyncGuard.h>
#include <IO/BufferWithOwnMemory.h>
#include <IO/PlatformFileIO.h>
#include <IO/ReadBufferFromFile.h>
#include <IO/WriteBufferFromFile.h>
#include <IO/WriteHelpers.h>
#include <IO/preadNoWait.h>
#include <Interpreters/Context.h>
#include <Interpreters/ProcessList.h>
#include <Interpreters/Set.h>
#include <Interpreters/validateUserDefinedTypeCheck.h>
#include <Parsers/ASTColumnDeclaration.h>
#include <Parsers/ASTCreateTypeQuery.h>
#include <Parsers/ASTDataType.h>
#include <Parsers/ParserCreateQuery.h>
#include <Parsers/ParserCreateTypeQuery.h>
#include <Parsers/parseQuery.h>


namespace CurrentMetrics
{
    extern const Metric OpenFileForRead;
    extern const Metric Read;
}

namespace ProfileEvents
{
    extern const Event DiskReadElapsedMicroseconds;
    extern const Event FileOpen;
    extern const Event ReadBufferFromFileDescriptorRead;
    extern const Event ReadBufferFromFileDescriptorReadBytes;
    extern const Event ReadBufferFromFileDescriptorReadFailed;
}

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

String hashedDefinitionFileName(UInt128 hash)
{
    return String(hashed_prefix) + getHexUIntLowercase(hash) + ".sql";
}

String hashedDefinitionFileName(const String & name)
{
    return hashedDefinitionFileName(sipHash128(name.data(), name.size()));
}

fs::path legacyDefinitionPath(const fs::path & directory, const String & name)
{
    return directory / (escapeForFileName(name) + ".sql");
}

std::optional<UInt128> tryParseDefinitionHash(std::string_view stem)
{
    if (!stem.starts_with(hashed_prefix))
        return {};
    stem.remove_prefix(hashed_prefix.size());
    if (stem.size() != 32 || !std::ranges::all_of(stem, [](char c) { return isNumericASCII(c) || (c >= 'a' && c <= 'f'); }))
        return {};
    return unhexUInt<UInt128>(stem.data());
}

[[noreturn]] void throwDefinitionNameMismatch(const fs::path & path, const String & stored_name)
{
    throw Exception(ErrorCodes::CORRUPTED_DATA, "Type name {} does not match its metadata file {}", backQuote(stored_name), path.string());
}

/// Grow the string by one read block at a time. A short read only advances
/// the cursor, so we never zero the rest of the same block again.
bool readStatementTail(StringWithMemoryTracking & sql, UInt64 file_size, const auto & read)
{
    size_t offset = sql.size();
    while (offset < file_size)
    {
        const auto end = offset + std::min<UInt64>(file_size - offset, DBMS_DEFAULT_BUFFER_SIZE);
        /// Once a full block has arrived, avoid repeatedly copying large definitions.
        /// Bound the speculative reservation even if the file size is stale. Beyond
        /// that bound keep geometric growth and cap only the final doubling.
        constexpr size_t max_early_reserve = 32 * DBMS_DEFAULT_BUFFER_SIZE;
        const size_t capacity = sql.capacity();
        if (end > capacity)
        {
            if (file_size - capacity <= capacity)
                sql.reserve(file_size);
            else if (offset >= DBMS_DEFAULT_BUFFER_SIZE && capacity < max_early_reserve)
                sql.reserve(std::min<UInt64>(file_size, max_early_reserve));
        }
        sql.resize(end);
        while (offset < end)
        {
            const auto bytes = read(sql.data() + offset, end - offset, offset);
            if (bytes <= 0)
            {
                sql.resize(offset);
                return false;
            }
            offset += static_cast<size_t>(bytes);
        }
    }
    return true;
}

StringWithMemoryTracking readStatement(const fs::path & path)
{
    /// Most definitions fit in one page. Avoid a 1 MiB allocation per file.
    std::array<char, 4096> buffer;
    StringWithMemoryTracking statement;
    ReadBufferFromFile in(path.string(), buffer.size(), -1, buffer.data());
    while (in.next())
    {
        const auto offset = statement.size();
        statement.append(in.position(), in.available());
        in.position() = in.buffer().end();
        if (offset >= buffer.size() || statement.size() < buffer.size() || !in.supportsExternalBufferMode())
            continue;

        PlatformFileVersion info;
        if (platformFileVersionOfDescriptor(in.getFD(), info) != 0 || !info.is_regular_file || info.size <= statement.size())
            continue;

        /// Read straight into the string. The size is only a hint. Continue
        /// reading to EOF even if the file grew.
        const auto read = [&](char * dest, size_t count, size_t)
        {
            in.set(dest, count);
            if (!in.next())
                return size_t{0};
            const size_t bytes = in.available();
            in.position() = in.buffer().end();
            return bytes;
        };
        if (!readStatementTail(statement, info.size, read))
            break;
        in.set(buffer.data(), buffer.size());
    }
    return statement;
}

struct DefinitionHeader
{
    std::string_view name;
    std::string_view tail;
};

/// Can also be called on a prefix. It need only contain the name and the separator.
std::optional<DefinitionHeader> tryReadHeader(std::string_view sql)
{
    constexpr std::string_view prefix = "CREATE TYPE ";
    constexpr std::string_view separator = " AS ";
    if (!sql.starts_with(prefix))
        return {};
    sql.remove_prefix(prefix.size());
    const auto split = sql.find(' ');
    if (split == std::string_view::npos || !sql.substr(split).starts_with(separator))
        return {};
    return DefinitionHeader{sql.substr(0, split), sql.substr(split + separator.size())};
}

/// Two bare identifiers and a final newline are the entire plain declaration.
/// Leave quoting, comments, checks and all other SQL to `ParserCreateTypeQuery`.
ASTPtr tryParsePlainDefinition(std::string_view sql)
{
    const auto header = tryReadHeader(sql);
    if (!header || !header->tail.ends_with('\n'))
        return {};
    const auto base = header->tail.substr(0, header->tail.size() - 1);
    if (!isValidIdentifier(base) || !isValidIdentifier(header->name))
        return {};

    auto query = make_intrusive<ASTCreateTypeQuery>();
    query->name = header->name;
    query->base_type = base;
    return query;
}

/// The AST owns its strings. Consume the source here so it does not stay in
/// the snapshot while we format the definition and build the result columns.
ASTPtr parseDefinition(const fs::path & path, StringWithMemoryTracking statement)
{
    if (auto plain = tryParsePlainDefinition(statement))
        return plain;
    ParserCreateTypeQuery parser;
    return parseQuery(parser, statement.data(), statement.data() + statement.size(), "in file " + path.string(), 0, 0, 0);
}

bool isLegacyAlias(const fs::path & path, const String & name, const String & stored_name)
{
    if (!equalsCaseInsensitive(name, stored_name))
        return false;
    const auto stored_path = legacyDefinitionPath(path.parent_path(), stored_name);
    return fs::exists(stored_path) && fs::equivalent(stored_path, path);
}

DefinitionFile findLegacyDefinition(const fs::path & directory, const String & name, const fs::path & hashed_path)
{
    const auto path = legacyDefinitionPath(directory, name);
    if (!existsOrFileNameTooLong([&] { return fs::exists(path); }))
        return {hashed_path, {}};

    auto ast = parseDefinition(path, readStatement(path));
    const auto & stored_name = ast->as<const ASTCreateTypeQuery &>().name;
    if (stored_name == name)
        return {path, std::move(ast)};

    /// A legacy file can be reached by another spelling. Only its stored name owns it.
    if (isLegacyAlias(path, name, stored_name))
        return {hashed_path, {}};
    throwDefinitionNameMismatch(path, stored_name);
}

DefinitionFile findDefinition(const fs::path & directory, const String & name)
{
    const auto path = directory / hashedDefinitionFileName(name);
    if (!fs::exists(path))
        return findLegacyDefinition(directory, name, path);

    auto ast = parseDefinition(path, readStatement(path));
    const auto & stored_name = ast->as<const ASTCreateTypeQuery &>().name;
    if (stored_name != name)
        throwDefinitionNameMismatch(path, stored_name);
    return {path, std::move(ast)};
}

struct DefinitionHashes
{
    HashSet<UInt128, UInt128TrivialHash> hashes;
    bool only_hashed = true;
};

/// Point lookups can skip missing files only in a small, entirely hashed catalog.
/// For a scan we can filter the hashed files even when legacy files also need to be read.
std::optional<DefinitionHashes> tryListDefinitionHashes(
    const fs::path & directory, std::optional<size_t> point_lookups, const std::function<bool()> & need_stop)
{
    constexpr size_t min_names_to_list = 512;
    if (point_lookups && *point_lookups < min_names_to_list)
        return {};

    DefinitionHashes files;
    std::error_code ec;
    for (fs::directory_iterator it(directory, ec); !ec && it != fs::directory_iterator{}; it.increment(ec))
    {
        if (need_stop())
            return DefinitionHashes{};
        if (point_lookups && files.hashes.size() >= *point_lookups)
            return {};
        const auto & path = it->path();
        const bool is_sql = path.extension() == ".sql";
        if (!is_sql && !point_lookups)
            continue;
        if (auto hash = is_sql ? tryParseDefinitionHash(path.stem().string()) : std::nullopt)
        {
            files.hashes.insert(*hash);
            if (!point_lookups && !it->is_regular_file(ec))
                files.only_hashed = false;
        }
        else if (point_lookups)
            return {};
        else
            files.only_hashed = false;
    }

    /// Point lookups may still be allowed when listing the directory is not.
    if (ec)
        return {};
    return files;
}

/// Only skip files for sets within the existing pruning limits. Whether we skip
/// unrelated metadata is observable if a file is malformed.
bool canFilterFiles(const Set::StringKeyStats & keys, size_t file_count)
{
    constexpr size_t min_text_bytes = 1 << 20;
    constexpr size_t bytes_per_file = 4 << 10;
    const size_t budget = min_text_bytes + file_count * bytes_per_file;
    return file_count && keys.count <= budget / (sizeof(std::string_view) + sizeof(UInt128))
        && keys.bytes <= std::max(min_text_bytes, budget - keys.count * sizeof(std::string_view));
}

/// Compare the work of visiting the string table with the files we could avoid
/// opening. Each entry has a string view and a saved hash in addition to the key.
/// One cached metadata read costs roughly 64 probes before counting key bytes.
bool preferReadingNames(const Set::StringKeyStats & keys, size_t expected_misses)
{
    constexpr size_t entry_bytes = sizeof(std::string_view) + sizeof(size_t);
    constexpr size_t bytes_per_file = 64 * entry_bytes;
    return keys.count * entry_bytes + keys.bytes > expected_misses * bytes_per_file;
}

/// Only trust a name if the normalized statement agrees with the canonical file name.
/// Other spellings and damaged statements require checking the hash against the set.
std::optional<std::string_view> tryReadStoredName(std::string_view statement, UInt128 hash)
{
    const auto header = tryReadHeader(statement);
    if (!header)
        return {};
    auto name = header->name;
    if (name.size() >= 2 && name.front() == '`' && name.back() == '`')
        name = name.substr(1, name.size() - 2);
    if (sipHash128(name.data(), name.size()) != hash)
        return {};
    return name;
}

struct Statement
{
    UInt128 hash;
    /// Empty until we have the full definition for this snapshot.
    StringWithMemoryTracking sql;
    const String * requested_name = nullptr;
    size_t uncompressed_size = 0;

    StringWithMemoryTracking consume()
    {
        if (!uncompressed_size)
            return std::move(sql);
        StringWithMemoryTracking result;
        result.resize_and_overwrite(uncompressed_size, [&](char * dest, size_t size) noexcept
        {
            const int bytes = LZ4_decompress_safe(sql.data(), dest, static_cast<int>(sql.size()), static_cast<int>(size));
            return bytes > 0 ? static_cast<size_t>(bytes) : 0;
        });
        if (result.size() != uncompressed_size)
            throw Exception(ErrorCodes::CORRUPTED_DATA, "Cannot decompress a type definition in the catalog snapshot");
        sql = StringWithMemoryTracking{};
        return result;
    }
};

struct Snapshot
{
    VectorWithMemoryTracking<Statement> files;
    size_t sql_bytes = 0;

    void add(UInt128 hash, StringWithMemoryTracking sql, const String * requested_name = nullptr)
    {
        auto & file = files.emplace_back(hash);
        file.requested_name = requested_name;
        capture(file, std::move(sql));
    }

    void capture(Statement & file, StringWithMemoryTracking sql)
    {
        /// A single large definition is consumed directly. When several must
        /// coexist, retain a compressed copy only if it saves at least 75%.
        constexpr size_t min_size_to_compress = 64 << 10;
        const bool compact = sql_bytes >= DBMS_DEFAULT_BUFFER_SIZE && sql.size() >= min_size_to_compress && sql.size() <= LZ4_MAX_INPUT_SIZE;
        sql_bytes += sql.size();
        if (compact)
        {
            Memory<> buffer(std::min<size_t>(sql.size() / 4, DBMS_DEFAULT_BUFFER_SIZE));
            const int size = LZ4_compress_default(sql.data(), buffer.data(), static_cast<int>(sql.size()), static_cast<int>(buffer.size()));
            if (size > 0)
            {
                file.uncompressed_size = sql.size();
                file.sql.assign(buffer.data(), static_cast<size_t>(size));
                return;
            }
        }
        file.sql = std::move(sql);
    }
};

/// Only the first read is speculative. A successful `preadNoWait` leaves the
/// descriptor position unchanged, so continue with positional reads in that case.
Int64 readStatementPart(int fd, char * buffer, size_t size, size_t offset, bool & use_nowait)
{
    CurrentMetrics::Increment metric_increment{CurrentMetrics::Read};
    ProfileEvents::increment(ProfileEvents::ReadBufferFromFileDescriptorRead);
    Stopwatch watch;
    Int64 bytes = -1;
    if (use_nowait)
    {
        bytes = offset ? platformPRead(fd, buffer, size, offset) : preadNoWait(fd, buffer, size, 0);
        if (!offset && bytes < 0 && isPreadNoWaitUnavailable(errno))
        {
            use_nowait = false;
            ProfileEvents::increment(ProfileEvents::ReadBufferFromFileDescriptorRead);
        }
    }
    if (!use_nowait)
        bytes = platformRead(fd, buffer, size);
    const int error = errno;
    ProfileEvents::increment(ProfileEvents::DiskReadElapsedMicroseconds, watch.elapsedMicroseconds());
    if (bytes > 0)
        ProfileEvents::increment(ProfileEvents::ReadBufferFromFileDescriptorReadBytes, bytes);
    else if (bytes < 0 && error != EAGAIN && error != EINTR)
        ProfileEvents::increment(ProfileEvents::ReadBufferFromFileDescriptorReadFailed);
    return bytes;
}

/// A short read does not prove that the statement is complete. Keep only a
/// complete match, otherwise the final snapshot will read it under the lock.
StringWithMemoryTracking tryCompleteStatement(int fd, std::string_view prefix, bool & use_nowait)
{
    PlatformFileVersion info;
    if (platformFileVersionOfDescriptor(fd, info) != 0 || !info.is_regular_file || info.size < prefix.size())
        return {};

    StringWithMemoryTracking sql;
    /// Do not allocate an arbitrary file size up front.
    sql.reserve(std::min<UInt64>(info.size, prefix.size() + DBMS_DEFAULT_BUFFER_SIZE));
    sql.assign(prefix);
    const auto read = [&](char * dest, size_t count, size_t offset)
    {
        return readStatementPart(fd, dest, count, offset, use_nowait);
    };
    if (!readStatementTail(sql, info.size, read))
        return {};
    return sql;
}

/// The catalog may change while we probe. An inconclusive read leaves the choice
/// of files to the exact key scan, which propagates errors for selected files.
bool tryMatchStoredName(const fs::path & path, UInt128 hash, const Set & names, Snapshot & matches, bool & use_nowait)
{
    int flags = O_RDONLY | O_CLOEXEC;
#if defined(O_NOFOLLOW) && defined(O_NONBLOCK)
    flags |= O_NOFOLLOW | O_NONBLOCK;
#endif
    ProfileEvents::increment(ProfileEvents::FileOpen);
    const int fd = platformOpenFile(path.string(), flags);
    if (fd < 0)
        return false;
    CurrentMetrics::Increment open_file{CurrentMetrics::OpenFileForRead};
    SCOPE_EXIT({
        [[maybe_unused]] const int err = ::close(fd);
        chassert(!err || errno == EINTR);
    });

    /// Do not read an unrequested, potentially large definition into the snapshot.
    std::array<char, 512> buffer;
    const auto bytes = readStatementPart(fd, buffer.data(), buffer.size(), 0, use_nowait);
    if (bytes <= 0)
        return false;
    const std::string_view prefix(buffer.data(), static_cast<size_t>(bytes));
    const auto name = tryReadStoredName(prefix, hash);
    if (!name)
        return false;
    const auto found = names.tryHasStringKey(*name);
    if (!found.has_value())
        return false;
    if (*found)
        matches.add(hash, tryCompleteStatement(fd, prefix, use_nowait));
    return true;
}

/// Move matches out of the directory listing. Once complete, the remaining hashes
/// are safe to skip even if we have to list the directory again after concurrent DDL.
bool retainMissingFiles(
    DefinitionHashes & files,
    const Set & names,
    const Set::StringKeyStats & keys,
    const fs::path & directory,
    Snapshot & matches,
    const std::function<bool()> & need_stop)
{
    const size_t file_count = files.hashes.size();
    if (!canFilterFiles(keys, file_count))
        return false;

    const auto match_hash = [&](std::string_view key)
    {
        if (need_stop())
            return false;
        const auto hash = sipHash128(key.data(), key.size());
        if (files.hashes.erase(hash))
            matches.files.emplace_back(hash);
        return !files.hashes.empty();
    };

    /// Near the point lookup limit avoid opening unrelated files. Otherwise
    /// estimate selectivity from a small fraction of keys in hash table order.
    constexpr size_t min_keys_to_sample = 16'384;
    if (!files.only_hashed || keys.count <= min_keys_to_sample)
        return names.tryForEachStringKey(keys.bytes, match_hash);

    constexpr size_t sample_stride = 64;
    const size_t sample_size = keys.count / sample_stride;
    size_t probes = 0;
    bool read_names = false;
    Stopwatch watch;
    const bool complete = names.tryForEachStringKey(keys.bytes, [&](std::string_view key)
    {
        if (!match_hash(key))
            return false;
        if (++probes == sample_size)
        {
            const auto expected_hits = std::min(file_count, matches.files.size() * sample_stride);
            read_names = preferReadingNames(keys, file_count - expected_hits);
        }
        return !read_names;
    });
    if (!read_names)
        return complete;

    /// The sample only chooses the direction. Only remove verified matches,
    /// and do not erase from the hash table while iterating over it.
    const auto key_scan_ns_per_file = watch.elapsedNanoseconds() * sample_stride / file_count;
    const size_t known = matches.files.size();
    bool use_nowait = preadNoWaitUnavailableReason().empty();
    bool scanned = true;
    size_t files_read = 0;
    watch.restart();
    for (const auto & cell : files.hashes)
    {
        const auto hash = cell.getKey();
        if (need_stop() || !tryMatchStoredName(directory / hashedDefinitionFileName(hash), hash, names, matches, use_nowait))
        {
            scanned = false;
            break;
        }

        /// Without `RWF_NOWAIT`, stop probing cold storage once misses cost
        /// more than twice the key scan estimate. Ignore sub-millisecond noise.
        ++files_read;
        if (!use_nowait && (files_read == 1 || files_read % 8 == 0))
        {
            const size_t misses = files_read - (matches.files.size() - known);
            const auto spent_on_misses = watch.elapsedNanoseconds() / files_read * misses;
            if (spent_on_misses > 1'000'000 && spent_on_misses / files_read > 2 * key_scan_ns_per_file)
            {
                scanned = false;
                break;
            }
        }
    }
    for (size_t i = known; i < matches.files.size(); ++i)
        files.hashes.erase(matches.files[i].hash);
    return scanned || names.tryForEachStringKey(keys.bytes, match_hash);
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
        ++metadata_version;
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
    if (query)
    {
        if (!fs::remove(path) && !if_exists)
            throw Exception(ErrorCodes::UNKNOWN_TYPE, "User-defined type {} doesn't exist", backQuote(name));
        ++metadata_version;
    }
    if (directory_sync)
        syncCatalogAfterChange(*directory_sync, name, "is absent");
}

ASTPtr UserDefinedTypeCatalog::tryGetDefinition(const String & name) const
{
    SharedLockGuard lock(mutex);
    auto file = findDefinition(directory, name);
    if (file.query)
        validateBaseType(file.query->as<const ASTCreateTypeQuery &>());
    return std::move(file.query);
}

void UserDefinedTypeCatalog::forEachDefinition(
    const NameFilter & filter,
    const ContextPtr & context,
    const std::function<void(const ASTCreateTypeQuery &, size_t)> & visit) const
{
    const auto * names = std::get_if<VectorWithMemoryTracking<String>>(&filter);
    if (names && names->empty())
        return;
    if (names && names->size() == 1)
    {
        if (auto ast = tryGetDefinition(names->front()))
            visit(ast->as<const ASTCreateTypeQuery &>(), 0);
        return;
    }

    const auto status = context->getProcessListElement();
    size_t visited = 0;
    /// Amortize the clock and cancellation mutex over a small batch of files.
    const auto need_stop = [&] { return status && visited++ % 32 == 0 && !status->checkTimeLimit(); };

    Snapshot snapshot;
    std::optional<UInt64> listed_version;
    std::optional<DefinitionHashes> excluded;
    const auto * large_set = std::get_if<ConstSetPtr>(&filter);
    if (const auto keys = large_set ? (*large_set)->tryGetStringKeyStats() : std::nullopt)
    {
        {
            SharedLockGuard lock(mutex);
            if (!fs::exists(directory))
                return;
            excluded = tryListDefinitionHashes(directory, std::nullopt, need_stop);
            if (excluded && excluded->only_hashed)
                listed_version = metadata_version;
        }

        /// Never hold the catalog lock while computing the intersection.
        if (excluded && !retainMissingFiles(*excluded, **large_set, *keys, directory, snapshot, need_stop))
        {
            if (listed_version)
            {
                for (const auto & cell : excluded->hashes)
                {
                    if (need_stop())
                        return;
                    snapshot.files.emplace_back(cell.getKey());
                }
            }
            excluded.reset();
        }
        if (listed_version && snapshot.files.empty())
            return; /// The first directory snapshot already proves the intersection empty.
        visited = 0;
    }

    /// A writer may have replaced files or added new matches during the probe.
    /// Only reuse the listing and the captured statements if the version still matches.
    {
        SharedLockGuard lock(mutex);
        if (!fs::exists(directory))
            return;

        if (listed_version && *listed_version == metadata_version)
        {
            for (auto & file : snapshot.files)
            {
                if (need_stop())
                    return;
                if (file.sql.empty())
                    snapshot.capture(file, readStatement(directory / hashedDefinitionFileName(file.hash)));
            }
        }
        else if (names)
        {
            const auto files = tryListDefinitionHashes(directory, names->size(), need_stop);
            if (files && files->hashes.empty())
                return;
            for (const auto & name : *names)
            {
                if (need_stop())
                    return;
                const auto hash = sipHash128(name.data(), name.size());
                if (files && !files->hashes.has(hash))
                    continue;
                const auto path = directory / hashedDefinitionFileName(hash);
                if (fs::exists(path))
                    snapshot.add(hash, readStatement(path), &name);
                else if (auto file = findLegacyDefinition(directory, name, path); file.query)
                {
                    const auto & query = file.query->as<const ASTCreateTypeQuery &>();
                    validateBaseType(query);
                    visit(query, 0);
                }
            }
        }
        else
        {
            snapshot = {};
            UnorderedSetWithMemoryTracking<String> listed_legacy_names;
            for (const auto & entry : fs::directory_iterator(directory))
            {
                if (need_stop())
                    return;
                const auto & path = entry.path();
                if (path.extension() != ".sql" || !entry.is_regular_file())
                    continue;

                const auto stem = path.stem().string();
                if (auto hash = tryParseDefinitionHash(stem))
                {
                    if (excluded && excluded->hashes.has(*hash))
                        continue;
                    snapshot.add(*hash, readStatement(path));
                    continue;
                }

                /// Resolving a legacy alias requires the live directory, including hashed precedence.
                const auto legacy_name = unescapeForFileName(stem);
                if (escapeForFileName(legacy_name) != stem)
                    continue;
                auto ast = parseDefinition(path, readStatement(path));
                const auto & query = ast->as<const ASTCreateTypeQuery &>();
                if (legacy_name != query.name && !isLegacyAlias(path, legacy_name, query.name))
                    throwDefinitionNameMismatch(path, query.name);
                if (fs::exists(directory / hashedDefinitionFileName(query.name)) || !listed_legacy_names.insert(query.name).second)
                    continue;
                validateBaseType(query);
                visit(query, 0);
            }
        }
    }

    visited = 0;
    for (auto & file : snapshot.files)
    {
        if (need_stop())
            return;
        const auto path = directory / hashedDefinitionFileName(file.hash);
        const auto ast = parseDefinition(path, file.consume());
        const auto & query = ast->as<const ASTCreateTypeQuery &>();
        if (file.requested_name ? query.name != *file.requested_name : file.hash != sipHash128(query.name.data(), query.name.size()))
            throwDefinitionNameMismatch(path, query.name);
        validateBaseType(query);
        visit(query, snapshot.sql_bytes);
    }
}

}
