#include "NativeMaintenance.h"
#include "core/DocEngine.h"
#include "core/security/SessionAuthority.h"
#ifdef NEXORA_RESTORE_GRAPH
#include "graph/GraphManager.h"
#endif
#include <fstream>
#include <rocksdb/db.h>
#include <rocksdb/env.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <unistd.h>
#endif

namespace nexora::updater {
// This capability is linked into the offline maintenance executable only. No
// public binding, token endpoint or raw handle is returned. Its caller has first
// authenticated and copied every bundle file into a private destination.
class RestoreValidationAccess {
  public:
    static Json validate(const fs::path &database, const fs::path &graphs) {
#ifndef NEXORA_RESTORE_GRAPH
        throw Error(ErrorCode::Unsupported, "Restore validation requires the graph-enabled build");
#else
        core::RocksSettings settings;
        settings.memory_budget_bytes = 64ULL * 1024 * 1024;
        settings.block_cache_bytes = 8ULL * 1024 * 1024;
        auto expected = normalize_format_inventory(offline_inventory(database));
        bool iam = expected.contains("iam");
        std::unique_ptr<core::DocEngine> engine(
            new core::DocEngine(database.string(), {}, settings, iam));
        engine->PauseDocumentMigration();
        auto checked = engine->IntegrityCheck(true);
        if (!checked.success)
            throw Error(ErrorCode::Untrusted,
                        "Restored document/index integrity failed: " + checked.error_msg);
        auto formats = engine->FormatVersions();
        if (!formats.success)
            throw Error(ErrorCode::Untrusted, "Restored formats unavailable");
        auto normalized = normalize_format_inventory(Json::parse(formats.data));
        if (normalized != expected)
            throw Error(ErrorCode::Untrusted, "Restored runtime changed persisted formats");
        if (iam) {
            security::requireEnrolledStore(*engine->txn_db_);
            security::SessionAuthority authority(*engine->txn_db_);
            if (authority.commitUncertain())
                throw Error(ErrorCode::Untrusted, "Restored IAM state is uncertain");
        }
        Json counts = Json::object();
        {
            graph::GraphManager manager(engine.get(), graphs);
            if (!manager.recoverStoredGraphs())
                throw Error(ErrorCode::Untrusted, "Restored graph/WAL recovery failed");
            for (const auto &name : manager.listGraphs()) {
                auto stats = manager.getStats(name);
                counts[name] = {{"nodes", stats.active_nodes}, {"edges", stats.active_edges}};
            }
            if (!manager.prepareShutdown())
                throw Error(ErrorCode::Io, "Restored graph shutdown failed");
        }
        if (!engine->PrepareShutdown().success)
            throw Error(ErrorCode::Io, "Restored document shutdown failed");
        return {{"integrity", Json::parse(checked.data)},
                {"formats", normalized},
                {"graphs", counts},
                {"iam_validated", iam}};
#endif
    }
};
namespace {
void require_owner_identity(const fs::path &path) {
#ifndef _WIN32
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0 || st.st_uid != geteuid())
        throw Error(ErrorCode::Permission, "Offline maintenance must run as the filesystem owner; "
                                           "use the configured service-user helper");
#endif
}
struct OfflineDatabase {
    rocksdb::FileLock *lock = nullptr;
    std::unique_ptr<rocksdb::DB> db;
    explicit OfflineDatabase(const fs::path &path) {
        if (!fs::is_regular_file(path / "CURRENT"))
            throw Error(ErrorCode::Invalid, "Existing RocksDB store required");
        auto status = rocksdb::Env::Default()->LockFile((path / "LOCK").string(), &lock);
        if (!status.ok())
            throw Error(ErrorCode::Conflict,
                        "Database must be stopped before offline maintenance: " +
                            status.ToString());
        struct QuietLogger final : rocksdb::Logger {
            void Logv(const char *, va_list) override {}
        };
        rocksdb::Options options;
        options.create_if_missing = false;
        options.info_log = std::make_shared<QuietLogger>();
        rocksdb::DB *raw = nullptr;
        status = rocksdb::DB::OpenForReadOnly(options, path.string(), &raw);
        if (!status.ok()) {
            rocksdb::Env::Default()->UnlockFile(lock);
            lock = nullptr;
            throw Error(ErrorCode::Io, "Cannot inspect RocksDB: " + status.ToString());
        }
        db.reset(raw);
    }
    ~OfflineDatabase() {
        db.reset();
        if (lock)
            rocksdb::Env::Default()->UnlockFile(lock);
    }
};
Json inventory(rocksdb::DB &db) {
    std::string bytes;
    auto status = db.Get(rocksdb::ReadOptions(), "meta:format:components", &bytes);
    if (status.IsNotFound())
        return {{"installed", false},
                {"automatic_compatibility", false},
                {"reason", "Legacy store has no component manifest"}};
    if (!status.ok())
        throw Error(ErrorCode::Io, status.ToString());
    auto actual = Json::parse(bytes);
    auto normalized = normalize_format_inventory({{"installed", true}, {"versions", actual}});
    std::string generation;
    status = db.Get(rocksdb::ReadOptions(), "meta:format:documents", &generation);
    if (!status.ok() || generation != std::to_string(actual.at("min_reader").get<unsigned>()))
        throw Error(ErrorCode::Incompatible,
                    "Storage reader fence does not match persisted inventory");
    return {{"installed", true},
            {"versions", normalized},
            {"reader_fence", generation},
            {"rocksdb_sequence", db.GetLatestSequenceNumber()},
            {"rocksdb_wal", "RocksDB-managed; no NexoraDB WAL format identifier"},
            {"catalog", "No separately versioned catalog format"},
            {"vector_indexes", "not_implemented"},
            {"query_metadata", "No separate native persisted query format identifier"}};
}
Json tree_files(const fs::path &root) {
    Json files = Json::object();
    for (auto &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_symlink() || (!entry.is_directory() && !entry.is_regular_file()))
            throw Error(ErrorCode::Permission, "Symlink/special file in offline bundle");
        if (entry.is_regular_file())
            files[entry.path().lexically_relative(root).string()] = {
                {"size", entry.file_size()}, {"sha256", sha256(entry.path())}};
    }
    return files;
}
void sync_tree(const fs::path &root) {
#ifndef _WIN32
    std::vector<fs::path> directories{root};
    for (auto &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_directory()) {
            directories.push_back(entry.path());
            continue;
        }
        int fd = open(entry.path().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            throw Error(ErrorCode::Io, "Cannot sync backup file");
        int rc = fsync(fd);
        close(fd);
        if (rc != 0)
            throw Error(ErrorCode::Io, "Backup fsync failed");
    }
    for (auto i = directories.rbegin(); i != directories.rend(); ++i) {
        int fd = open(i->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            throw Error(ErrorCode::Io, "Cannot sync backup directory");
        int rc = fsync(fd);
        close(fd);
        if (rc != 0)
            throw Error(ErrorCode::Io, "Backup directory fsync failed");
    }
#endif
}
void disjoint(const fs::path &target, const fs::path &source) {
    auto a = fs::weakly_canonical(target), b = fs::canonical(source);
    auto nested = [](auto &p, auto &base) {
        auto rel = p.lexically_relative(base);
        return rel.empty() || (!rel.is_absolute() && !rel.empty() && *rel.begin() != "..");
    };
    if (nested(a, b) || nested(b, a))
        throw Error(ErrorCode::Invalid, "Backup source/destination trees must be disjoint");
}
} // namespace
Json offline_inventory(const fs::path &path) {
    require_trusted_path(fs::absolute(path).lexically_normal(), false, true);
    require_owner_identity(path);
    OfflineDatabase database(path);
    return inventory(*database.db);
}
Json create_offline_backup(const fs::path &database, const fs::path &graphs,
                           const fs::path &target) {
#if !defined(__linux__)
    throw Error(ErrorCode::Unsupported, "Offline backup integration is Linux-only");
#else
    require_trusted_path(database, false, true);
    require_trusted_path(graphs, false, true);
    require_owner_identity(database);
    require_owner_identity(graphs);
    require_trusted_path(target.parent_path(), false, true);
    disjoint(target, database);
    disjoint(target, graphs);
    if (fs::exists(target))
        throw Error(ErrorCode::Conflict, "Backup target exists; never overwrite a recovery point");
    struct GraphLease {
        int fd = -1;
        explicit GraphLease(const fs::path &root) {
            fd = open((root / ".nexora-admin.lock").c_str(),
                      O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
                if (fd >= 0)
                    close(fd);
                fd = -1;
                throw Error(ErrorCode::Conflict, "Graph manager must be stopped before backup");
            }
        }
        ~GraphLease() {
            if (fd >= 0)
                close(fd);
        }
    } graph_lock(graphs);
    struct StorageLeases {
        std::vector<int> files;
        ~StorageLeases() {
            for (auto fd : files)
                close(fd);
        }
    } storage_leases;
    for (auto &entry : fs::recursive_directory_iterator(graphs))
        if (entry.path().filename().string().ends_with(".storage.lock")) {
            int fd = open(entry.path().c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
                if (fd >= 0)
                    close(fd);
                throw Error(ErrorCode::Conflict, "Standalone graph writer is active");
            }
            storage_leases.files.push_back(fd);
        }
    OfflineDatabase source(database);
    auto formats = inventory(*source.db);
    auto files = tree_files(database);
    (void)files;
    tree_files(graphs);
    auto stage = fs::path(target.string() + ".incomplete");
    if (!fs::create_directory(stage))
        throw Error(ErrorCode::Conflict, "Interrupted backup staging exists");
    fs::permissions(stage, fs::perms::owner_all);
    fs::copy(database, stage / "documents", fs::copy_options::recursive);
    fs::copy(graphs, stage / "graphs", fs::copy_options::recursive);
    // Same native RocksDB recovery/checksum verifier, never active-store repair.
    {
        OfflineDatabase copy(stage / "documents");
        auto checked = copy.db->VerifyChecksum();
        if (!checked.ok())
            throw Error(ErrorCode::Untrusted, "Copied RocksDB checksum verification failed");
    }
    auto contents = tree_files(stage);
    Json manifest = {{"bundle_version", 2},
                     {"created_at", now_seconds()},
                     {"consistency", "offline-quiescent-document-and-graph"},
                     {"source_database", fs::canonical(database).string()},
                     {"source_graphs", fs::canonical(graphs).string()},
                     {"inventory", formats},
                     {"files", contents},
                     {"sst_checksums_verified", true},
                     {"restore_validated", false}};
    atomic_write(stage / "bundle.json", manifest.dump());
    sync_tree(stage);
    // No replacing an existing bundle. Parent directory is trusted by its caller.
    if (syscall(SYS_renameat2, AT_FDCWD, stage.c_str(), AT_FDCWD, target.c_str(), 1) != 0)
        throw Error(ErrorCode::Conflict, "Backup publication failed; target was never overwritten");
    int parent =
        open(target.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0)
        throw Error(ErrorCode::Io, "Cannot open backup parent");
    int synced = fsync(parent);
    close(parent);
    if (synced != 0)
        throw Error(ErrorCode::Io, "Backup publication fsync failed");
    return {{"path", target.string()},
            {"bundle_digest", sha256(target / "bundle.json")},
            {"created_at", manifest.at("created_at")},
            {"file_integrity", true},
            {"sst_checksums", true},
            {"restore_validated", false},
            {"inventory", formats}};
#endif
}
Json verify_offline_backup(const fs::path &bundle, const fs::path &database, const fs::path &graphs,
                           std::chrono::seconds max_age, bool restore) {
    require_trusted_path(bundle, false, true);
    require_trusted_path(bundle / "bundle.json", false);
    require_owner_identity(bundle);
    auto manifest = read_json(bundle / "bundle.json");
    if (manifest.at("bundle_version") != 2 ||
        manifest.at("consistency") != "offline-quiescent-document-and-graph" ||
        manifest.at("source_database") != fs::weakly_canonical(database).string() ||
        manifest.at("source_graphs") != fs::weakly_canonical(graphs).string())
        throw Error(ErrorCode::Incompatible, "Backup scope or format mismatch");
    auto now = now_seconds();
    auto created = manifest.at("created_at").get<int64_t>();
    if (created < 0 || created > now || max_age.count() < 1)
        throw Error(ErrorCode::Incompatible, "Invalid backup time or freshness interval");
    int64_t age = now - created;
    if (age > max_age.count())
        throw Error(ErrorCode::Incompatible,
                    "Backup is not within the required freshness interval");
    auto files = tree_files(bundle);
    files.erase("bundle.json");
    if (files != manifest.at("files"))
        throw Error(ErrorCode::Untrusted, "Backup file-set or checksum mismatch");
    OfflineDatabase copy(bundle / "documents");
    auto status = copy.db->VerifyChecksum();
    if (!status.ok())
        throw Error(ErrorCode::Untrusted, "Backup RocksDB checksum verification failed");
    if (inventory(*copy.db).at("versions") != manifest.at("inventory").at("versions"))
        throw Error(ErrorCode::Untrusted, "Backup persisted inventory changed");
    // Release read-only handles before the separate copy is opened by the engine.
    copy.db.reset();
    rocksdb::Env::Default()->UnlockFile(copy.lock);
    copy.lock = nullptr;
    if (restore) {
#if defined(__linux__)
        std::string pattern = (bundle.parent_path() / ".nexora-restore-drill-XXXXXX").string();
        std::vector<char> temporary(pattern.begin(), pattern.end());
        temporary.push_back(0);
        if (!mkdtemp(temporary.data()))
            throw Error(ErrorCode::Io, "Cannot reserve private restore-drill directory");
        fs::path reservation(temporary.data());
        try {
            auto restored =
                restore_offline_backup(bundle, database, graphs, reservation / "restored", max_age);
            fs::remove_all(reservation);
            return {{"verified", true},
                    {"bundle_digest", sha256(bundle / "bundle.json")},
                    {"restore_validated", true},
                    {"restore_report", restored},
                    {"inventory", manifest.at("inventory")},
                    {"path", bundle.string()},
                    {"age_seconds", age},
                    {"file_integrity", true},
                    {"sst_checksums", true}};
        } catch (...) {
            fs::remove_all(reservation);
            throw;
        }
#else
        throw Error(ErrorCode::Unsupported, "Restore drill is Linux-only");
#endif
    }
    return {{"verified", true},           {"bundle_digest", sha256(bundle / "bundle.json")},
            {"file_integrity", true},     {"sst_checksums", true},
            {"restore_validated", false}, {"age_seconds", age},
            {"path", bundle.string()},    {"inventory", manifest.at("inventory")}};
}
Json restore_offline_backup(const fs::path &bundle, const fs::path &database,
                            const fs::path &graphs, const fs::path &target,
                            std::chrono::seconds max_age) {
#if !defined(__linux__)
    throw Error(ErrorCode::Unsupported, "Offline restore is Linux-only");
#else
    auto verified = verify_offline_backup(bundle, database, graphs, max_age, false);
    require_trusted_path(target.parent_path(), false, true);
    require_owner_identity(target.parent_path());
    disjoint(target, bundle);
    // Original sources can be absent, but may never be overwritten or contained.
    for (const auto &source : {database, graphs}) {
        auto a = fs::weakly_canonical(target), b = fs::weakly_canonical(source);
        auto related = [](const fs::path &x, const fs::path &y) {
            auto rel = x.lexically_relative(y);
            return !rel.empty() && !rel.is_absolute() && *rel.begin() != "..";
        };
        if (related(a, b) || related(b, a))
            throw Error(ErrorCode::Invalid, "Restore destination overlaps original storage");
    }
    if (fs::exists(target) || fs::is_symlink(fs::symlink_status(target)))
        throw Error(ErrorCode::Conflict, "Restore never replaces an existing destination");
    auto stage = fs::path(target.string() + ".incomplete");
    if (!fs::create_directory(stage))
        throw Error(ErrorCode::Conflict, "Interrupted restore staging exists; inspect it first");
    fs::permissions(stage, fs::perms::owner_all);
    fs::copy(bundle / "documents", stage / "documents", fs::copy_options::recursive);
    fs::copy(bundle / "graphs", stage / "graphs", fs::copy_options::recursive);
    auto manifest = read_json(bundle / "bundle.json");
    if (tree_files(stage) != manifest.at("files"))
        throw Error(ErrorCode::Untrusted, "Restored copy file-set/checksum mismatch");
    auto first = RestoreValidationAccess::validate(stage / "documents", stage / "graphs");
    auto second = RestoreValidationAccess::validate(stage / "documents", stage / "graphs");
    if (first != second ||
        first.at("formats") != normalize_format_inventory(manifest.at("inventory")))
        throw Error(ErrorCode::Untrusted,
                    "Restore/reopen changed logical counts or storage formats");
    // Recheck the original bundle after recovery: neither source nor bundle is repaired.
    verify_offline_backup(bundle, database, graphs, max_age, false);
    Json report = {
        {"restore_validated", true},       {"bundle_digest", verified.at("bundle_digest")},
        {"validated_at", now_seconds()},   {"engine_reopen_verified", true},
        {"graph_recovery_verified", true}, {"report", first}};
    atomic_write(stage / "restore-report.json", report.dump());
    sync_tree(stage);
    if (syscall(SYS_renameat2, AT_FDCWD, stage.c_str(), AT_FDCWD, target.c_str(), 1) != 0)
        throw Error(ErrorCode::Conflict, "Restore publication failed; no destination replaced");
    int fd = open(target.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        throw Error(ErrorCode::Io, "Cannot sync restore parent");
    int rc = fsync(fd);
    close(fd);
    if (rc != 0)
        throw Error(ErrorCode::Io, "Restore publication fsync failed");
    report["path"] = target.string();
    return report;
#endif
}
} // namespace nexora::updater
