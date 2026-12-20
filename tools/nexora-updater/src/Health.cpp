#include "Supervisor.h"
#include <curl/curl.h>
#include <thread>

namespace nexora::updater {
namespace {
std::string credential(const Configuration &c) {
    fs::path file = c.settings.at("health").at("token_file").get<std::string>();
    require_trusted_path(file, true);
    auto token = read_file(file, 512);
    while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back())))
        token.pop_back();
    if (token.size() < 32 || token.size() > 256 ||
        std::any_of(token.begin(), token.end(),
                    [](unsigned char ch) { return ch < 33 || ch > 126; }))
        throw Error(ErrorCode::Permission, "Invalid maintenance credential");
    return token;
}
Json request_health(const Configuration &c) {
    auto &settings = c.settings.at("health");
    std::string url =
        settings.value("url", std::string("http://127.0.0.1:8000/health/maintenance"));
    CURLU *parsed = curl_url();
    if (!parsed)
        throw Error(ErrorCode::Io, "Cannot parse health URL");
    auto part = [&](CURLUPart type) {
        char *value = nullptr;
        auto rc = curl_url_get(parsed, type, &value, 0);
        std::string s = rc == CURLUE_OK ? value : "";
        curl_free(value);
        return s;
    };
    bool valid = curl_url_set(parsed, CURLUPART_URL, url.c_str(), 0) == CURLUE_OK &&
                 part(CURLUPART_SCHEME) == "http" &&
                 (part(CURLUPART_HOST) == "127.0.0.1" || part(CURLUPART_HOST) == "localhost" ||
                  part(CURLUPART_HOST) == "[::1]") &&
                 part(CURLUPART_USER).empty() && part(CURLUPART_PASSWORD).empty() &&
                 part(CURLUPART_QUERY).empty() && part(CURLUPART_FRAGMENT).empty() &&
                 part(CURLUPART_PATH) == "/health/maintenance";
    curl_url_cleanup(parsed);
    if (!valid)
        throw Error(
            ErrorCode::Permission,
            "Maintenance credentials may only be sent to the fixed loopback health endpoint");
    auto token = credential(c);
    std::string header = "X-Nexora-Maintenance: " + token;
    CURL *curl = curl_easy_init();
    if (!curl)
        throw Error(ErrorCode::Network, "Cannot initialize health client");
    auto headers = curl_slist_append(nullptr, header.c_str());
    std::string body;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 2L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(
        curl, CURLOPT_WRITEFUNCTION, +[](char *p, size_t s, size_t n, void *ctx) -> size_t {
            auto &out = *static_cast<std::string *>(ctx);
            if (s * n > 65536 - out.size())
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
    curl_slist_free_all(headers);
    if (rc != CURLE_OK || status != 200)
        throw Error(ErrorCode::Network, "Structured maintenance health unavailable (HTTP " +
                                            std::to_string(status) + ")");
    return Json::parse(body);
}
class StrictMaintenance final : public IMaintenanceCoordinator {
    Configuration config_;
    std::shared_ptr<platform::IServiceManager> service_;
    std::optional<Manifest> target_;
    Json run_backup(const std::vector<std::string> &arguments) {
        const auto &b = config_.settings.at("backup");
        fs::path helper = b.at("helper").get<std::string>();
        require_trusted_path(helper, true);
        std::vector<std::string> args = arguments;
        fs::path executable = helper;
        if (b.value("run_as_service_user", false)) {
            executable = "/usr/sbin/runuser";
            require_trusted_path(executable, true);
            args = {"--user", "nexoradb", "--", helper.string()};
            args.insert(args.end(), arguments.begin(), arguments.end());
        }
        auto p = process_runner()->run(executable, args,
                                       std::chrono::seconds(b.value("timeout_seconds", 600)));
        require_process(p, "Offline backup verification");
        return Json::parse(p.output);
    }

  public:
    StrictMaintenance(Configuration c, std::shared_ptr<platform::IServiceManager> s)
        : config_(std::move(c)), service_(std::move(s)) {}
    void set_target(const Manifest &m) override { target_ = m; }
    bool supports_structured_recovery() const override { return true; }
    bool backup_planned() const override {
        return config_.settings.contains("backup") &&
               (config_.settings.at("backup").value("create_before_activation", false) ||
                config_.settings.at("backup").contains("bundle"));
    }
    MaintenanceReport preflight(const Manifest &, const Environment &env) override {
        auto health = host_health(config_, env.installed.str(), env.formats);
        return {health.at("complete"),
                config_.policy.maintenance_window,
                health.at("native").value("migration_status", "") != "idle",
                env.backup_verified,
                health.at("complete"),
                "Structured native readiness, persisted inventory and local maintenance policy"};
    }
    void request_graceful_shutdown() override {
        auto r = service_->request(config_.service, platform::ServiceOperation::Stop);
        if (!r)
            throw Error(ErrorCode::RecoveryRequired, r.error->message);
    }
    Json after_shutdown(const Manifest &m, const Environment &env, const std::string &id) override {
        if (!m.data.at("backup_required").get<bool>())
            return Json::object();
        if (!config_.settings.contains("backup"))
            throw Error(ErrorCode::RecoveryRequired, "No configured backup provider");
        const auto &b = config_.settings.at("backup");
        std::string db = b.at("database"), graphs = b.at("graphs");
        fs::path bundle;
        if (b.value("create_before_activation", false)) {
            fs::path directory = b.at("directory").get<std::string>();
            require_trusted_path(directory, false, true);
            bundle = directory / id;
            run_backup({"backup", "--db", db, "--graphs", graphs, "--output", bundle.string()});
        } else
            bundle = b.at("bundle").get<std::string>();
        auto proof = run_backup(
            {"verify-backup", "--bundle", bundle.string(), "--db", db, "--graphs", graphs,
             "--max-age-seconds", std::to_string(b.value("max_age_seconds", 86400)),
             "--require-restore", b.value("require_restore_validation", false) ? "true" : "false"});
        if (!proof.at("verified").get<bool>())
            throw Error(ErrorCode::RecoveryRequired, "Backup verification failed");
        if (b.value("require_restore_validation", false) &&
            !proof.value("restore_validated", false))
            throw Error(ErrorCode::Unsupported,
                        "Backup has file/SST verification but no verified restore drill");
        auto backed = normalize_format_inventory(proof.at("inventory"));
        if (backed != env.formats)
            throw Error(ErrorCode::RecoveryRequired,
                        "Offline backup inventory differs from pre-shutdown inventory");
        return proof;
    }
    bool post_update_health() override {
        if (!target_)
            return false;
        Json formats = Json::object();
        auto &contracts = target_->data.contains("component_formats")
                              ? target_->data.at("component_formats")
                              : target_->data.at("formats");
        for (auto &[name, value] : contracts.items())
            formats[name] = value.at("write");
        auto end = std::chrono::steady_clock::now() + config_.service_timeout;
        do {
            try {
                if (host_health(config_, target_->version.str(), formats)
                        .at("complete")
                        .get<bool>())
                    return true;
            } catch (const std::exception &) {
            }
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
Json host_health(const Configuration &config, const std::optional<std::string> &version,
                 const Json &formats) {
    auto native = request_health(config);
    Json checks = Json::array();
    bool complete = true;
    auto check = [&](std::string name, bool supported, bool ok) {
        checks.push_back(
            {{"check", name}, {"status", supported ? (ok ? "ok" : "failed") : "unsupported"}});
        complete &= supported && ok;
    };
    for (auto *name : {"native_initialized", "storage_open", "storage_healthy", "indexes_ready"})
        check(name, native.contains(name), native.value(name, false));
    check("software_version", native.contains("version") && native.contains("native_version"),
          version && native.value("version", "") == *version &&
              native.value("native_version", "") == *version);
    check("admission_running", native.contains("lifecycle"),
          native.value("lifecycle", "") == "running");
    check("native_migrations_idle", native.contains("migration_status"),
          native.value("migration_status", "") == "idle");
    bool inventory_ok = false;
    try {
        inventory_ok = !formats.empty() &&
                       normalize_format_inventory(native.at("format_inventory")) == formats;
    } catch (const std::exception &) {
    }
    check("persisted_formats", native.contains("format_inventory"), inventory_ok);
    if (config.settings.contains("backup")) {
        const auto &backup = config.settings.at("backup");
        auto database = fs::weakly_canonical(backup.at("database").get<std::string>()).string();
        auto graphs = fs::weakly_canonical(backup.at("graphs").get<std::string>()).string();
        check("database_scope", native.contains("storage_identity"),
              native.value("storage_identity", "") == sha256_bytes(database));
        check("graph_scope", native.contains("graph_identity"),
              native.value("graph_identity", "") == sha256_bytes(graphs));
    }
    return {{"complete", complete},
            {"checks", checks},
            {"native", native},
            {"observed_at", now_seconds()}};
}
std::unique_ptr<IMaintenanceCoordinator>
strict_maintenance_adapter(const Configuration &c,
                           std::shared_ptr<platform::IServiceManager> service) {
    return std::make_unique<StrictMaintenance>(c, std::move(service));
}
} // namespace nexora::updater
