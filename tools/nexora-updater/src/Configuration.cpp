#include "Supervisor.h"
#include <curl/curl.h>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace nexora::updater {
Configuration Configuration::read(const fs::path &path, bool privileged) {
#ifndef _WIN32
    if (privileged && geteuid() != 0)
        throw Error(ErrorCode::Permission,
                    "Installation and approval require local administrator authorization");
    privileged = privileged || geteuid() == 0;
#endif
    require_trusted_path(fs::absolute(path).lexically_normal(), privileged);
    auto j = read_json(path);
    Configuration c;
    c.settings = j;
    auto retention = j.value("history_retention_events", 10000);
    if (retention < 128 || retention > 100000)
        throw Error(ErrorCode::Invalid, "History retention must be 128..100000 events");
    auto download = j.value("download", Json::object());
    auto timeout_download = download.value("timeout_seconds", 60),
         retries = download.value("retries", 2);
    auto bytes = download.value("max_artifact_bytes", uint64_t(512) * 1024 * 1024);
    if (timeout_download < 1 || timeout_download > 600 || retries < 0 || retries > 3 || bytes < 1 ||
        bytes > 4ULL * 1024 * 1024 * 1024)
        throw Error(ErrorCode::Invalid, "Invalid download limits");
    auto channel = j.value("update_channel", std::string("stable"));
    if (channel != "stable" && channel != "prerelease")
        throw Error(ErrorCode::Invalid, "Unknown update channel");
    if (j.at("schema") != 1)
        throw Error(ErrorCode::Invalid, "Unknown updater configuration schema");
    c.state_directory = j.at("state_directory").get<std::string>();
    c.staging_directory = j.at("staging_directory").get<std::string>();
    c.installation_root = j.at("installation_root").get<std::string>();
    c.maintenance_file =
        j.value("maintenance_file", (c.state_directory / "legacy-maintenance.json").string());
    c.service = j.value("service", std::string("nexoradb.service"));
    if (c.service != "nexoradb.service")
        throw Error(ErrorCode::Permission, "Updater controls only nexoradb.service");
    for (auto &p : {c.state_directory, c.staging_directory, c.installation_root})
        require_trusted_path(p, privileged, true);
    if (c.state_directory == c.installation_root || c.staging_directory == c.installation_root)
        throw Error(ErrorCode::Invalid,
                    "Installation and staging/state directories must be distinct");
    auto disjoint = [](const fs::path &a, const fs::path &b) {
        auto left = fs::weakly_canonical(a), right = fs::weakly_canonical(b);
        auto contains = [](const fs::path &parent, const fs::path &child) {
            auto relative = child.lexically_relative(parent);
            return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
        };
        if (contains(left, right) || contains(right, left))
            throw Error(ErrorCode::Invalid,
                        "Installation, data and backup scopes must not overlap");
    };
    disjoint(c.installation_root, c.state_directory);
    disjoint(c.installation_root, c.staging_directory);
    if (j.contains("backup")) {
        const auto &backup = j.at("backup");
        fs::path database = backup.at("database").get<std::string>();
        fs::path graphs = backup.at("graphs").get<std::string>();
        require_trusted_path(database, false, true);
        require_trusted_path(graphs, false, true);
        disjoint(database, graphs);
        for (const auto &source : {database, graphs})
            for (const auto &destination :
                 {c.installation_root, c.state_directory, c.staging_directory})
                disjoint(source, destination);
        require_trusted_path(backup.at("helper").get<std::string>(), privileged);
        if (backup.value("create_before_activation", false)) {
            fs::path directory = backup.at("directory").get<std::string>();
            require_trusted_path(directory, false, true);
            for (const auto &scope :
                 {database, graphs, c.installation_root, c.state_directory, c.staging_directory})
                disjoint(directory, scope);
        }
        if (backup.contains("bundle"))
            require_trusted_path(backup.at("bundle").get<std::string>(), false, true);
        auto age = backup.value("max_age_seconds", 86400);
        auto timeout = backup.value("timeout_seconds", 300);
        if (age < 1 || timeout < 1 || timeout > 1800)
            throw Error(ErrorCode::Invalid, "Invalid backup age or timeout");
    }
    auto &t = j.at("trust");
    c.trust = {t.at("key_id"), t.at("public_key_hex"), t.at("minimum_sequence"),
               t.at("expires_at")};
    auto &e = j.at("environment");
    c.environment = {Version::parse(e.at("installed_version")),
                     e.at("os"),
                     e.at("arch"),
                     e.value("python", std::string()),
                     e.at("provider"),
                     e.at("scope"),
                     e.at("formats"),
                     fs::space(c.installation_root).available,
                     false};
    if (c.environment.scope != c.installation_root.string())
        throw Error(ErrorCode::Invalid,
                    "Approval scope must be the exact configured installation root");
    if (c.environment.provider == "pip" || c.environment.provider == "uv") {
        if (!j.contains("health"))
            throw Error(ErrorCode::Invalid,
                        "Managed installation requires structured native health configuration");
        auto settings = j.at("managed_python");
        settings["provider"] = c.environment.provider;
        c.managed = ManagedEnvironment::read(c.installation_root, settings, privileged);
        auto actual = inspect_python(
            *process_runner(), c.installation_root / "current/venv/bin/python", c.managed->helper);
        c.installation_inventory = actual.data;
        if (!actual.managed || actual.scope != c.environment.scope ||
            actual.provider != c.environment.provider)
            throw Error(ErrorCode::Permission,
                        "Current package environment is not the configured managed server");
        c.environment.installed = Version::parse(actual.version);
        auto runtime = actual.data.at("python_version").get<std::string>();
        c.environment.python = runtime.substr(0, runtime.find_last_of('.'));
    }
#if defined(__linux__)
    if (c.environment.os != "linux")
        throw Error(ErrorCode::Incompatible, "Configured OS does not match the updater host");
#elif defined(_WIN32)
    if (c.environment.os != "windows")
        throw Error(ErrorCode::Incompatible, "Configured OS does not match the updater host");
#endif
#if defined(__x86_64__) || defined(_M_X64)
    if (c.environment.arch != "x86_64")
        throw Error(ErrorCode::Incompatible,
                    "Configured architecture does not match the updater host");
#elif defined(__aarch64__) || defined(_M_ARM64)
    if (c.environment.arch != "aarch64")
        throw Error(ErrorCode::Incompatible,
                    "Configured architecture does not match the updater host");
#else
    throw Error(ErrorCode::Unsupported, "Updater host architecture is not supported");
#endif
    auto installed_metadata = c.installation_root / "current/release.json";
    if (c.environment.provider == "standalone" && fs::exists(installed_metadata)) {
        // Resolve the one intentional activation symlink, then validate its tree.
        auto resolved = fs::canonical(installed_metadata);
        auto versions = fs::canonical(c.installation_root / "versions");
        auto relative = resolved.lexically_relative(versions);
        if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
            throw Error(ErrorCode::Permission, "Installed metadata is outside the versioned tree");
        require_trusted_path(resolved, privileged);
        auto installed = Manifest::parse(read_json(resolved));
        c.environment.installed = installed.version;
        // Software metadata never certifies the current database format.
    }
    auto journal_path = c.state_directory / "journal.json";
    auto inventory_path = c.state_directory / "native-inventory.json";
    if (fs::exists(inventory_path)) {
        require_trusted_path(inventory_path, privileged);
        c.environment.formats = normalize_format_inventory(read_json(inventory_path));
    }
    c.environment.backup_planned =
        j.contains("backup") && (j.at("backup").value("create_before_activation", false) ||
                                 j.at("backup").contains("bundle"));
    if (fs::exists(journal_path)) {
        if (privileged)
            require_trusted_path(journal_path, true);
        // Installation identity comes from the active package/release, never a
        // maximum historical journal version (which can differ after recovery).
    }
    if (!j.contains("health") && fs::exists(c.maintenance_file)) {
        require_trusted_path(c.maintenance_file, privileged);
        auto attestation = read_json(c.maintenance_file);
        c.environment.backup_verified = attestation.value("backup_verified", false) &&
                                        attestation.value("expires_at", int64_t(0)) > now_seconds();
    }
    std::string mode = j.value("mode", std::string("notify_only"));
    if (mode == "disabled")
        c.policy.mode = UpdateMode::Disabled;
    else if (mode == "notify_only")
        c.policy.mode = UpdateMode::NotifyOnly;
    else if (mode == "download_and_ask")
        c.policy.mode = UpdateMode::DownloadAndAsk;
    else if (mode == "auto_install_patch")
        c.policy.mode = UpdateMode::AutoInstallPatch;
    else
        throw Error(ErrorCode::Invalid, "Unknown update policy");
    auto permissions = j.value("permissions", Json::object());
    c.policy.permissions = {permissions.value("check", true), permissions.value("download", false),
                            permissions.value("install", false),
                            permissions.value("restart", false),
                            permissions.value("migrate", false)};
    c.policy.auto_patch_opt_in = j.value("auto_patch_opt_in", false);
    c.policy.maintenance_window = j.value("maintenance_window", false);
    auto timeout = j.value("service_timeout_seconds", 60);
    if (timeout < 1 || timeout > 300)
        throw Error(ErrorCode::Invalid, "Invalid service timeout");
    c.service_timeout = std::chrono::seconds(timeout);
    return c;
}
namespace {
bool local_health() {
    CURL *curl = curl_easy_init();
    if (!curl)
        return false;
    std::string body;
    curl_easy_setopt(curl, CURLOPT_URL, "http://127.0.0.1:8000/health");
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 2L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(
        curl, CURLOPT_WRITEFUNCTION, +[](char *p, size_t s, size_t n, void *context) -> size_t {
            auto &out = *static_cast<std::string *>(context);
            if (s * n > 4096 - out.size())
                return 0;
            try {
                out.append(p, s * n);
                return s * n;
            } catch (...) {
                return 0;
            }
        });
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    auto rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK || status != 200)
        return false;
    try {
        return Json::parse(body).at("message") == "ok";
    } catch (...) {
        return false;
    }
}
class Maintenance final : public IMaintenanceCoordinator {
    Configuration config_;
    std::shared_ptr<platform::IServiceManager> services_;

  public:
    Maintenance(Configuration c, std::shared_ptr<platform::IServiceManager> s)
        : config_(std::move(c)), services_(std::move(s)) {}
    MaintenanceReport preflight(const Manifest &m, const Environment &env) override {
        require_trusted_path(config_.maintenance_file, true);
        auto j = read_json(config_.maintenance_file);
        if (j.at("expires_at").get<int64_t>() <= now_seconds() || j.at("scope") != env.scope ||
            j.at("target_version") != m.version.str() ||
            j.at("migration_digest") != sha256_bytes(m.data.at("migrations").dump()))
            return {false, false, true,
                    false, false, "Maintenance attestation missing, expired or mismatched"};
        return {local_health(),
                j.at("maintenance_permitted"),
                j.at("migration_active"),
                j.at("backup_verified"),
                j.at("storage_compatible"),
                "Local administrator attestation plus server liveness; no recovery subsystem "
                "certification"};
    }
    void request_graceful_shutdown() override {
        auto result = services_->request(config_.service, platform::ServiceOperation::Stop);
        if (!result)
            throw Error(ErrorCode::RecoveryRequired,
                        "Graceful service stop failed: " + result.error->message);
    }
    bool post_update_health() override {
        auto end = std::chrono::steady_clock::now() + config_.service_timeout;
        do {
            if (local_health())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        } while (std::chrono::steady_clock::now() < end);
        return false;
    }
    void recovery_required(const std::string &reason) override {
        atomic_write(
            config_.state_directory / "recovery-required.json",
            Json{{"at", now_seconds()}, {"reason", reason}, {"automatic_repair", false}}.dump());
    }
};
} // namespace
std::unique_ptr<IMaintenanceCoordinator>
maintenance_adapter(const Configuration &c, std::shared_ptr<platform::IServiceManager> s) {
    if (c.settings.contains("health")) {
        extern std::unique_ptr<IMaintenanceCoordinator> strict_maintenance_adapter(
            const Configuration &, std::shared_ptr<platform::IServiceManager>);
        return strict_maintenance_adapter(c, std::move(s));
    }
    return std::make_unique<Maintenance>(c, std::move(s));
}
} // namespace nexora::updater
