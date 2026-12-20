#include "Lifecycle.h"
#include <fstream>
#include <sodium.h>
#include <system_error>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nexora::lifecycle {
namespace {
void io_check(bool ok, const std::string &what) {
    if (!ok)
        throw Error(errno == EACCES || errno == EPERM ? ErrorCode::Permission : ErrorCode::Io,
                    what);
}
Json empty_journal() {
    return {{"schema", 1},
            {"records", Json::object()},
            {"history", Json::array()},
            {"sequence", 0},
            {"manifest_digest", ""}};
}
Json load(const fs::path &p) {
    if (!fs::exists(p))
        return empty_journal();
    auto j = read_json(p);
    if (j.at("schema") != 1 || !j.at("records").is_object() || !j.at("history").is_array())
        throw Error(ErrorCode::Invalid, "Invalid lifecycle journal");
    return j;
}
void history(Json &j, const std::string &id, const std::string &step, const Json &details,
             size_t limit) {
    if (j["history"].size() >= limit) {
        auto removed = j["history"].size() - limit + 1;
        j["history"].erase(j["history"].begin(), j["history"].begin() + removed);
        j["history_truncated_events"] = j.value("history_truncated_events", uint64_t(0)) + removed;
    }
    j["history_retention"] = limit;
    j["history"].push_back(
        {{"id", id}, {"step", step}, {"at", now_seconds()}, {"details", details}});
}
} // namespace
std::string read_file(const fs::path &p, size_t limit) {
    std::ifstream in(p, std::ios::binary);
    if (!in)
        throw Error(errno == EACCES || errno == EPERM ? ErrorCode::Permission : ErrorCode::Io,
                    "Cannot read " + p.string());
    std::string out;
    char block[16384];
    while (in) {
        in.read(block, sizeof(block));
        auto n = static_cast<size_t>(in.gcount());
        if (out.size() + n > limit)
            throw Error(ErrorCode::Invalid, "File exceeds limit");
        out.append(block, n);
    }
    if (!in.eof())
        throw Error(ErrorCode::Io, "Read failed");
    return out;
}
Json read_json(const fs::path &p) {
    try {
        return Json::parse(read_file(p, 16 * 1024 * 1024));
    } catch (const Json::exception &e) {
        throw Error(ErrorCode::Invalid, std::string("Invalid JSON: ") + e.what());
    }
}
std::string sha256_bytes(const std::string &data) {
    unsigned char digest[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(digest, reinterpret_cast<const unsigned char *>(data.data()), data.size());
    char hex[crypto_hash_sha256_BYTES * 2 + 1];
    sodium_bin2hex(hex, sizeof(hex), digest, sizeof(digest));
    return hex;
}
std::string sha256(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    if (!in)
        throw Error(ErrorCode::Io, "Cannot hash artifact");
    crypto_hash_sha256_state state;
    crypto_hash_sha256_init(&state);
    char block[65536];
    while (in) {
        in.read(block, sizeof(block));
        crypto_hash_sha256_update(&state, reinterpret_cast<unsigned char *>(block), in.gcount());
    }
    if (!in.eof())
        throw Error(ErrorCode::Io, "Artifact read failed");
    unsigned char digest[32];
    char hex[65];
    crypto_hash_sha256_final(&state, digest);
    sodium_bin2hex(hex, sizeof(hex), digest, sizeof(digest));
    return hex;
}
void require_trusted_path(const fs::path &path, bool root_owned, bool directory) {
    if (!path.is_absolute() || path.lexically_normal() != path)
        throw Error(ErrorCode::Permission, "Path must be absolute and normalized");
#ifdef _WIN32
    (void)root_owned;
    (void)directory;
    throw Error(ErrorCode::Unsupported,
                "Windows filesystem trust ACL verification is not implemented");
#else
    fs::path current;
    for (const auto &component : path) {
        current /= component;
        struct stat st{};
        if (lstat(current.c_str(), &st) != 0 || S_ISLNK(st.st_mode))
            throw Error(ErrorCode::Permission,
                        "Missing or symlinked trusted path: " + current.string());
        if (root_owned && (st.st_uid != 0 || (st.st_mode & 0022) != 0))
            throw Error(ErrorCode::Permission,
                        "Trusted path must be root-owned and not group/world writable: " +
                            current.string());
        if (current != path && !S_ISDIR(st.st_mode))
            throw Error(ErrorCode::Permission, "Ancestor is not a directory");
        if (current == path && (directory ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)))
            throw Error(ErrorCode::Permission, "Wrong trusted path type");
    }
#endif
}
void atomic_write(const fs::path &path, const std::string &data) {
#ifdef _WIN32
    (void)path;
    (void)data;
    throw Error(ErrorCode::Unsupported, "Durable Windows journal not implemented");
#else
    auto parent = path.parent_path();
    if (parent.empty())
        parent = ".";
    if (fs::is_symlink(fs::symlink_status(path)))
        throw Error(ErrorCode::Permission, "Refusing symlink journal");
    std::string pattern = (parent / ("." + path.filename().string() + ".XXXXXX")).string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back(0);
    int fd = mkstemp(name.data());
    io_check(fd >= 0, "Cannot create journal temporary file");
    bool renamed = false;
    try {
        size_t offset = 0;
        while (offset < data.size()) {
            auto n = write(fd, data.data() + offset, data.size() - offset);
            if (n < 0 && errno == EINTR)
                continue;
            io_check(n > 0, "Journal write failed");
            offset += n;
        }
        io_check(fsync(fd) == 0, "Journal fsync failed");
        io_check(close(fd) == 0, "Journal close failed");
        fd = -1;
        io_check(rename(name.data(), path.c_str()) == 0, "Journal rename failed");
        renamed = true;
        int dir = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        io_check(dir >= 0, "Cannot open journal directory");
        int rc = fsync(dir);
        close(dir);
        io_check(rc == 0, "Directory fsync failed");
    } catch (...) {
        if (fd >= 0)
            close(fd);
        if (!renamed)
            unlink(name.data());
        throw;
    }
#endif
}
struct FileLock::Impl {
#ifndef _WIN32
    int fd = -1;
    ~Impl() {
        if (fd >= 0) {
            flock(fd, LOCK_UN);
            close(fd);
        }
    }
#endif
};
FileLock::FileLock(const fs::path &path) : impl_(std::make_unique<Impl>()) {
#ifdef _WIN32
    (void)path;
    throw Error(ErrorCode::Unsupported, "Windows update lock not implemented");
#else
    impl_->fd = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    io_check(impl_->fd >= 0, "Cannot open update lock");
    struct stat st{};
    if (fstat(impl_->fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077) != 0)
        throw Error(ErrorCode::Permission, "Untrusted update lock");
    if (flock(impl_->fd, LOCK_EX | LOCK_NB) != 0)
        throw Error(ErrorCode::Conflict, "Another update operation holds the lock");
#endif
}
FileLock::~FileLock() = default;
Journal::Journal(fs::path p, size_t limit) : path_(std::move(p)), history_limit_(limit) {
    if (limit < 128 || limit > 100000)
        throw Error(ErrorCode::Invalid, "History retention must be 128..100000 events");
}
Json Journal::snapshot() const {
    FileLock lock(path_.string() + ".lock");
    return load(path_);
}
void Journal::create(const std::string &id, Json record) {
    FileLock lock(path_.string() + ".lock");
    auto j = load(path_);
    if (id.empty() || j["records"].contains(id))
        throw Error(ErrorCode::Conflict, "Duplicate update request");
    record["state"] = stage_name(Stage::Discovered);
    record["id"] = id;
    j["records"][id] = std::move(record);
    history(j, id, "discovered", Json::object(), history_limit_);
    atomic_write(path_, j.dump());
}
void Journal::transition(const std::string &id, Stage next, const Json &details) {
    FileLock lock(path_.string() + ".lock");
    auto j = load(path_);
    auto &record = j["records"].at(id);
    if (!valid_transition(parse_stage(record.at("state")), next))
        throw Error(ErrorCode::Conflict, "Invalid update state transition");
    record.update(details);
    record["state"] = stage_name(next);
    history(j, id, stage_name(next), details, history_limit_);
    atomic_write(path_, j.dump());
}
void Journal::checkpoint(const std::string &id, const std::string &step, const Json &details) {
    FileLock lock(path_.string() + ".lock");
    auto j = load(path_);
    auto &record = j["records"].at(id);
    record.update(details);
    record["last_step"] = step;
    history(j, id, step, details, history_limit_);
    atomic_write(path_, j.dump());
}
void Journal::accept_metadata(const Manifest &m, const std::string &digest) {
    FileLock lock(path_.string() + ".lock");
    auto j = load(path_);
    auto seq = j.value("sequence", uint64_t(0));
    if (m.sequence < seq || (m.sequence == seq && j.value("manifest_digest", "") != digest))
        throw Error(ErrorCode::Rollback, "Release metadata rollback or sequence equivocation");
    auto now = now_seconds();
    if (now + 300 < j.value("last_checked_at", int64_t(0)))
        throw Error(ErrorCode::Untrusted, "Clock moved behind trusted lifecycle state");
    j["sequence"] = m.sequence;
    j["manifest_digest"] = digest;
    j["last_checked_at"] = now;
    atomic_write(path_, j.dump());
}
void Journal::recover_completed(const std::string &id, const Json &evidence) {
    FileLock lock(path_.string() + ".lock");
    auto j = load(path_);
    auto &record = j["records"].at(id);
    if (record.at("state") != "recovery_required" ||
        !evidence.value("active_artifact_verified", false) ||
        !evidence.value("structured_health_verified", false) ||
        !evidence.value("migrations_complete", false))
        throw Error(ErrorCode::RecoveryRequired, "Recovery evidence is incomplete");
    record["state"] = "completed";
    record["recovered"] = true;
    record["installed_version"] = record.at("version");
    record["recovery_evidence"] = evidence;
    record["committed_at"] = now_seconds();
    history(j, id, "recovery_committed", evidence, history_limit_);
    atomic_write(path_, j.dump());
}
void Journal::recover_aborted(const std::string &id, const Json &evidence) {
    FileLock lock(path_.string() + ".lock");
    auto j = load(path_);
    auto &record = j["records"].at(id);
    if (record.at("state") != "recovery_required" ||
        !evidence.value("previous_runtime_verified", false) ||
        !evidence.value("structured_health_verified", false) ||
        !evidence.value("no_storage_migration", false))
        throw Error(ErrorCode::RecoveryRequired, "Aborted update recovery evidence is incomplete");
    record["state"] = "failed";
    record["recovered"] = true;
    record["recovery_evidence"] = evidence;
    history(j, id, "aborted_update_recovery_verified", evidence, history_limit_);
    atomic_write(path_, j.dump());
}
std::string stage_name(Stage s) {
    static const std::vector<std::string> names = {"discovered",
                                                   "compatibility_checked",
                                                   "downloading",
                                                   "downloaded",
                                                   "verifying",
                                                   "verified",
                                                   "staged",
                                                   "awaiting_approval",
                                                   "approved",
                                                   "installing",
                                                   "verifying_installation",
                                                   "completed",
                                                   "failed",
                                                   "recovery_required"};
    return names.at(static_cast<size_t>(s));
}
Stage parse_stage(const std::string &s) {
    for (int i = 0; i <= static_cast<int>(Stage::RecoveryRequired); ++i)
        if (stage_name(static_cast<Stage>(i)) == s)
            return static_cast<Stage>(i);
    throw Error(ErrorCode::Invalid, "Unknown lifecycle state");
}
bool valid_transition(Stage from, Stage to) {
    if (from == Stage::Completed || from == Stage::Failed || from == Stage::RecoveryRequired)
        return false;
    if (to == Stage::RecoveryRequired)
        return true;
    if (to == Stage::Failed)
        return from < Stage::Installing;
    return static_cast<int>(to) == static_cast<int>(from) + 1;
}
} // namespace nexora::lifecycle
