#pragma once
#include <atomic>
#include <chrono>
#include <compare>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace nexora::lifecycle {
using Json = nlohmann::json;
namespace fs = std::filesystem;
enum class ErrorCode {
    Invalid,
    Network,
    RateLimited,
    Offline,
    Untrusted,
    Expired,
    Rollback,
    Incompatible,
    Permission,
    Conflict,
    Io,
    Cancelled,
    Unsupported,
    RecoveryRequired
};
class Error : public std::runtime_error {
  public:
    ErrorCode code;
    Error(ErrorCode c, const std::string &m) : std::runtime_error(m), code(c) {}
};
struct Version {
    uint64_t major = 0, minor = 0, patch = 0;
    std::string prerelease, build;
    static Version parse(const std::string &);
    std::string str() const;
    std::strong_ordering operator<=>(const Version &) const;
    bool operator==(const Version &other) const { return (*this <=> other) == 0; }
};
std::string release_type(const Version &from, const Version &to);
int64_t now_seconds();
std::string sha256(const fs::path &);
std::string sha256_bytes(const std::string &);
std::string read_file(const fs::path &, size_t limit = 4 * 1024 * 1024);
Json read_json(const fs::path &);
void atomic_write(const fs::path &, const std::string &);
// Verifies each path component. Privileged configuration must be root-owned,
// non-symlink, and not writable by group/other, including ancestors.
void require_trusted_path(const fs::path &, bool root_owned, bool directory = false);
class FileLock {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    explicit FileLock(const fs::path &);
    ~FileLock();
};

struct Artifact {
    std::string id, url, digest, os, arch, provider, filename;
    uint64_t size = 0;
};
struct Manifest {
    Json data;
    Version version;
    uint64_t sequence = 0;
    int64_t expires = 0;
    std::vector<Artifact> artifacts;
    static Manifest parse(const Json &);
};
struct Trust {
    std::string key_id, public_key_hex;
    uint64_t minimum_sequence = 0;
    int64_t expires = 0;
};
// Envelope {signed: "exact JSON bytes", key_id: ..., signature: hex Ed25519}.
Manifest verify_manifest(const Json &envelope, const Trust &, int64_t now);

struct Environment {
    Version installed;
    std::string os, arch, python, provider, scope;
    Json formats; // storage, wal, catalog, index, protocol: integers
    uint64_t available_bytes = 0;
    bool backup_verified = false;
    bool backup_planned = false;
};
enum class CompatibilityStatus {
    Compatible,
    WithMigration,
    IntermediateRequired,
    ManualApprovalRequired,
    UnsupportedEnvironment,
    Incompatible,
    InsufficientInformation
};
struct Compatibility {
    CompatibilityStatus status;
    std::vector<std::string> reasons;
    bool automatic_allowed() const { return status == CompatibilityStatus::Compatible; }
};
Compatibility evaluate(const Manifest &, const Artifact &, const Environment &);
std::vector<Version> plan_upgrade(const Version &, const Version &, const std::vector<Manifest> &);
enum class UpdateMode { Disabled, NotifyOnly, DownloadAndAsk, AutoInstallPatch };
struct Permissions {
    bool check = false, download = false, install = false, restart = false, migrate = false;
};
struct Policy {
    UpdateMode mode = UpdateMode::NotifyOnly;
    bool auto_patch_opt_in = false, maintenance_window = false;
    Permissions permissions;
};
std::string policy_action(const Policy &, const Compatibility &, const Version &, const Manifest &);

struct HttpResponse {
    long status = 0;
    std::string body;
};
class IHttpClient {
  public:
    virtual ~IHttpClient() = default;
    virtual HttpResponse get(const std::string &, size_t max_bytes,
                             std::atomic_bool *cancel = nullptr) = 0;
    virtual void download(const Artifact &, const fs::path &, std::atomic_bool *,
                          std::function<void(uint64_t, uint64_t)> progress) = 0;
};
std::unique_ptr<IHttpClient> make_http_client(int timeout_seconds = 60, int retries = 2);
struct Release {
    Version version;
    std::string source, notes;
    std::vector<Artifact> artifacts;
};
class IReleaseProvider {
  public:
    virtual ~IReleaseProvider() = default;
    virtual std::string name() const = 0;
    virtual std::vector<Release> discover(bool include_prerelease) = 0;
};
std::unique_ptr<IReleaseProvider> github_provider(IHttpClient &, std::string repository);
std::unique_ptr<IReleaseProvider> pypi_provider(IHttpClient &, std::string project);
Json discover_cached(IReleaseProvider &, const fs::path &cache, bool offline, bool prerelease);

enum class Stage {
    Discovered,
    CompatibilityChecked,
    Downloading,
    Downloaded,
    Verifying,
    Verified,
    Staged,
    AwaitingApproval,
    Approved,
    Installing,
    VerifyingInstallation,
    Completed,
    Failed,
    RecoveryRequired
};
std::string stage_name(Stage);
bool valid_transition(Stage, Stage);
Stage parse_stage(const std::string &);
class Journal {
    fs::path path_;
    size_t history_limit_ = 10000;

  public:
    explicit Journal(fs::path, size_t history_retention = 10000);
    Json snapshot() const;
    void create(const std::string &id, Json record);
    void transition(const std::string &id, Stage next, const Json &details = Json::object());
    void checkpoint(const std::string &id, const std::string &step,
                    const Json &details = Json::object());
    void accept_metadata(const Manifest &, const std::string &manifest_digest);
    void recover_completed(const std::string &id, const Json &evidence);
    void recover_aborted(const std::string &id, const Json &evidence);
    const fs::path &path() const { return path_; }
};
struct Approval {
    std::string version, artifact_digest, scope, migration_digest, manifest_digest;
    int64_t expires = 0;
    Permissions permissions;
    static Approval parse(const Json &);
    void verify(const Manifest &, const Artifact &, const Environment &, const Json &envelope,
                int64_t now) const;
};
class Controller {
    IHttpClient &http_;
    Journal &journal_;
    Trust trust_;
    std::function<void()> notify_;

  public:
    Controller(IHttpClient &h, Journal &j, Trust t, std::function<void()> notify = {})
        : http_(h), journal_(j), trust_(std::move(t)), notify_(std::move(notify)) {}
    Json stage(const Json &envelope, const std::string &artifact_id, const Environment &,
               const Policy &, const fs::path &directory, std::atomic_bool *cancel = nullptr);
    void approve(const std::string &id, const Approval &, const Environment &);
};
} // namespace nexora::lifecycle
