#include "NativeMaintenance.h"
#include "Supervisor.h"
#include <curl/curl.h>
#include <iostream>
#include <thread>
#ifndef _WIN32
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
using namespace nexora::updater;
namespace platform = nexora::platform;
namespace {
Json health(unsigned port) {
    CURL *curl = curl_easy_init();
    std::string body, url = "http://127.0.0.1:" + std::to_string(port) + "/health";
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 1L);
    curl_easy_setopt(
        curl, CURLOPT_WRITEFUNCTION, +[](char *p, size_t s, size_t n, void *ptr) -> size_t {
            static_cast<std::string *>(ptr)->append(p, s * n);
            return s * n;
        });
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    auto rc = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK)
        throw Error(ErrorCode::Network, "Fixture server is not ready");
    return Json::parse(body);
}
class FixtureService : public platform::IServiceManager {
    fs::path root_, data_;
    unsigned port_;
    pid_t child_ = -1;

  public:
    FixtureService(fs::path root, fs::path data, unsigned port)
        : root_(std::move(root)), data_(std::move(data)), port_(port) {}
    ~FixtureService() {
        if (child_ > 0) {
            kill(child_, SIGTERM);
            int status;
            waitpid(child_, &status, 0);
        }
    }
    platform::Result<bool> available() override { return platform::Result<bool>::success(true); }
    platform::Result<platform::ServiceInfo> inspect(const std::string &name) override {
        platform::ServiceInfo info;
        info.exists = true;
        info.name = name;
        info.executable = (root_ / "current/bin/nexoradb").string();
        info.state = child_ > 0 ? platform::ServiceState::Running : platform::ServiceState::Stopped;
        return platform::Result<platform::ServiceInfo>::success(info);
    }
    platform::Result<bool> request(const std::string &,
                                   platform::ServiceOperation operation) override {
        if (operation == platform::ServiceOperation::Stop) {
            if (child_ > 0) {
                kill(child_, SIGTERM);
                int status = 0;
                auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                while (waitpid(child_, &status, WNOHANG) == 0) {
                    if (std::chrono::steady_clock::now() > end)
                        return platform::Result<bool>::failure(platform::ServiceError::Timeout,
                                                               "Fixture shutdown deadline");
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                child_ = -1;
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                    return platform::Result<bool>::failure(platform::ServiceError::Rejected,
                                                           "Fixture server failed shutdown");
            }
        } else if (operation == platform::ServiceOperation::Start) {
            std::vector<std::string> storage = {(root_ / "current/venv/bin/python").string(),
                                                "-I",
                                                "-B",
                                                "-m",
                                                "nexoradb.fixture_server",
                                                data_.string(),
                                                std::to_string(port_)};
            std::vector<char *> args;
            for (auto &s : storage)
                args.push_back(s.data());
            args.push_back(nullptr);
            std::vector<std::string> env_storage = {"PATH=/usr/bin:/bin", "HOME=/nonexistent",
                                                    "PYTHONDONTWRITEBYTECODE=1"};
            std::vector<char *> env;
            for (auto &s : env_storage)
                env.push_back(s.data());
            env.push_back(nullptr);
            int rc =
                posix_spawn(&child_, storage[0].c_str(), nullptr, nullptr, args.data(), env.data());
            if (rc)
                return platform::Result<bool>::failure(platform::ServiceError::SystemError,
                                                       "Fixture spawn failed");
            auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (std::chrono::steady_clock::now() < end) {
                try {
                    health(port_);
                    return platform::Result<bool>::success(true);
                } catch (...) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                }
            }
            return platform::Result<bool>::failure(platform::ServiceError::Timeout,
                                                   "Fixture readiness timeout");
        }
        return platform::Result<bool>::success(true);
    }
};
class FixtureMaintenance : public IMaintenanceCoordinator {
    FixtureService &service_;
    unsigned port_;
    fs::path db_, graphs_, backups_;
    std::optional<Manifest> target_;
    bool corrupt_backup_ = false;
    bool restore_validation_ = false;

  public:
    FixtureMaintenance(FixtureService &s, unsigned p, fs::path db, fs::path graphs,
                       fs::path backups, bool corrupt = false, bool restore = false)
        : service_(s), port_(p), db_(std::move(db)), graphs_(std::move(graphs)),
          backups_(std::move(backups)), corrupt_backup_(corrupt), restore_validation_(restore) {}
    bool supports_structured_recovery() const override { return true; }
    bool backup_planned() const override { return true; }
    void set_target(const Manifest &m) override { target_ = m; }
    MaintenanceReport preflight(const Manifest &, const Environment &env) override {
        auto h = health(port_);
        bool ok = h.at("version") == env.installed.str() &&
                  h.at("native_version") == env.installed.str() &&
                  normalize_format_inventory(h.at("formats")) == env.formats;
        return {ok, true, false, false, ok, "Real fixture process/native/store readiness"};
    }
    void request_graceful_shutdown() override {
        auto r = service_.request("nexoradb.service", platform::ServiceOperation::Stop);
        if (!r)
            throw Error(ErrorCode::Io, r.error->message);
    }
    Json after_shutdown(const Manifest &, const Environment &, const std::string &id) override {
        create_offline_backup(db_, graphs_, backups_ / id);
        if (corrupt_backup_)
            atomic_write(backups_ / id / "graphs/unexpected", "tampered");
        return verify_offline_backup(backups_ / id, db_, graphs_, std::chrono::seconds(3600),
                                     restore_validation_);
    }
    bool post_update_health() override {
        auto h = health(port_);
        return target_ && h.at("version") == target_->version.str() &&
               h.at("native_version") == target_->version.str() && h.at("found") == true;
    }
    void recovery_required(const std::string &reason) override { std::cerr << reason << '\n'; }
};
} // namespace
int main(int argc, char **argv) {
    try {
        if (argc != 2)
            return 2;
        auto config = read_json(argv[1]);
        fs::path root = config.at("root").get<std::string>();
        ManagedEnvironment managed = ManagedEnvironment::read(root, config.at("managed"), false);
        Journal journal(root / "state/journal.json");
        auto envelope = read_json(config.at("envelope").get<std::string>());
        auto t = config.at("trust");
        Trust trust{t.at("key_id"), t.at("public_key_hex"), t.at("minimum_sequence"),
                    t.at("expires_at")};
        auto m = verify_manifest(envelope, trust, now_seconds());
        unsigned port = config.at("port");
        FixtureService service(root, root / "data", port);
        auto started = service.request("nexoradb.service", platform::ServiceOperation::Start);
        if (!started)
            throw Error(ErrorCode::Io, started.error->message);
        auto before = health(port);
        Environment env{Version::parse(before.at("version")),
                        "linux",
                        "x86_64",
                        "3.10",
                        managed.provider,
                        root.string(),
                        normalize_format_inventory(before.at("formats")),
                        fs::space(root).available,
                        false,
                        true};
        // Fixture HTTP transport only substitutes public registry delivery. Signature,
        // staging, wheel verification and all installers/supervisor logic are real.
        class LocalArtifacts : public IHttpClient {
            fs::path source_;

          public:
            explicit LocalArtifacts(fs::path p) : source_(std::move(p)) {}
            HttpResponse get(const std::string &, size_t, std::atomic_bool *) override {
                throw Error(ErrorCode::Unsupported, "Fixture release discovery is local");
            }
            void download(const Artifact &a, const fs::path &output, std::atomic_bool *,
                          std::function<void(uint64_t, uint64_t)> cb) override {
                fs::copy_file(source_ / a.filename, output);
                if (sha256(output) != a.digest)
                    throw Error(ErrorCode::Untrusted, "Fixture artifact mismatch");
                cb(a.size, a.size);
            }
        } http(config.at("wheelhouse").get<std::string>());
        Policy policy;
        policy.mode = UpdateMode::DownloadAndAsk;
        policy.permissions = {true, true, true, true, false};
        Controller controller(http, journal, trust);
        auto staged =
            controller.stage(envelope, m.artifacts[0].id, env, policy, root / "state/staging");
        std::string id = staged.at("id");
        Approval approval{m.version.str(),
                          m.artifacts[0].digest,
                          root.string(),
                          sha256_bytes(m.data.at("migrations").dump()),
                          sha256_bytes(envelope.at("signed")),
                          now_seconds() + 600,
                          {true, true, true, true, false}};
        controller.approve(id, approval, env);
        auto provider = managed_python_provider(managed);
        FixtureMaintenance maintenance(service, port, root / "data", root / "graphs",
                                       root / "backups", config.value("corrupt_backup", false),
                                       config.value("restore_validation", false));
        auto fail = config.value("failure_checkpoint", std::string());
        Supervisor supervisor(journal, trust, env, service, "nexoradb.service", *provider,
                              maintenance, std::chrono::seconds(15), [&](const std::string &point) {
                                  if (point == fail)
                                      throw Error(ErrorCode::Io,
                                                  "Injected preparation interruption");
                              });
        try {
            supervisor.apply(id, approval);
        } catch (...) {
            if (config.value("recover_previous", false)) {
                if (service.inspect("nexoradb.service").value->state ==
                    platform::ServiceState::Stopped)
                    service.request("nexoradb.service", platform::ServiceOperation::Start);
                supervisor.recover_verified(id);
            }
            throw;
        }
        auto after = health(port);
        service.request("nexoradb.service", platform::ServiceOperation::Stop);
        auto record = journal.snapshot().at("records").at(id);
        if (record.at("state") != "completed" || !fs::exists(root / "versions/0.5.2/venv") ||
            after.at("version") != m.version.str())
            throw Error(ErrorCode::Io,
                        "Managed integration did not commit/retain previous version");
        std::cout << Json{{"provider", managed.provider},
                          {"state", record.at("state")},
                          {"version", after.at("version")},
                          {"native_version", after.at("native_version")},
                          {"backup_verified", record.at("backup").at("verified")},
                          {"previous_retained", true}}
                         .dump()
                  << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
