#pragma once
#include "Supervisor.h"
#include <fstream>
#include <gtest/gtest.h>
#include <sodium.h>

namespace nexora::lifecycle::test {
using namespace nexora::updater;
inline std::string hex(const unsigned char *bytes, size_t n) {
    std::string out(n * 2 + 1, '\0');
    sodium_bin2hex(out.data(), out.size(), bytes, n);
    out.pop_back();
    return out;
}
struct Temporary {
    fs::path path;
    Temporary() {
        unsigned char random[16];
        randombytes_buf(random, sizeof(random));
        path = fs::temp_directory_path() / ("nexora-lifecycle-test-" + hex(random, sizeof(random)));
        fs::create_directory(path);
        fs::permissions(path, fs::perms::owner_all);
    }
    ~Temporary() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};
struct Fixture {
    Temporary temporary;
    unsigned char public_key[crypto_sign_PUBLICKEYBYTES], secret_key[crypto_sign_SECRETKEYBYTES];
    Trust trust;
    Json document;
    std::string payload = "signed executable fixture";
    Environment env;
    Fixture() {
        if (sodium_init() < 0)
            throw std::runtime_error("sodium");
        crypto_sign_keypair(public_key, secret_key);
        trust = {"test-key", hex(public_key, sizeof(public_key)), 1, now_seconds() + 3600};
        document = {{"schema_version", 1},
                    {"version", "0.5.4"},
                    {"sequence", 1},
                    {"issued_at", now_seconds() - 1},
                    {"expires_at", now_seconds() + 1800},
                    {"channel", "stable"},
                    {"release_date", "2026-11-07"},
                    {"release_type", "patch"},
                    {"security_severity", "none"},
                    {"advisories", Json::array()},
                    {"changelog", "Test release"},
                    {"status", "published"},
                    {"operating_systems", {"linux"}},
                    {"architectures", {"x86_64"}},
                    {"python_versions", {"3.10"}},
                    {"upgrade_from", {"0.5.3"}},
                    {"intermediate_versions", Json::array()},
                    {"migrations", Json::array()},
                    {"restart_required", true},
                    {"backup_required", true},
                    {"rollback_eligible", false},
                    {"rollout_percent", 100},
                    {"minimum_free_bytes", 1024},
                    {"formats", Json::object()},
                    {"artifacts", Json::array({{{"id", "linux"},
                                                {"url", "https://github.com/test/release"},
                                                {"sha256", sha256_bytes(payload)},
                                                {"os", "linux"},
                                                {"arch", "x86_64"},
                                                {"provider", "standalone"},
                                                {"filename", "nexoradb"},
                                                {"size", payload.size()}}})}};
        for (auto *name : {"storage", "wal", "catalog", "index", "protocol"})
            document["formats"][name] = {{"read", {1}}, {"write", 1}};
        env = {Version::parse("0.5.3"), "linux",        "x86_64",    "3.10", "standalone",
               temporary.path.string(), Json::object(), 1024 * 1024, true};
        for (auto *name : {"storage", "wal", "catalog", "index", "protocol"})
            env.formats[name] = uint64_t(1);
    }
    Manifest manifest() { return Manifest::parse(Json::parse(document.dump())); }
    Json envelope() {
        auto body = document.dump();
        unsigned char signature[crypto_sign_BYTES];
        crypto_sign_detached(signature, nullptr,
                             reinterpret_cast<const unsigned char *>(body.data()), body.size(),
                             secret_key);
        return {{"signed", body},
                {"key_id", trust.key_id},
                {"signature", hex(signature, sizeof(signature))}};
    }
    Approval approval(const Json &envelope) {
        return {document.at("version"),
                document.at("artifacts")[0].at("sha256"),
                env.scope,
                sha256_bytes(document.at("migrations").dump()),
                sha256_bytes(envelope.at("signed")),
                now_seconds() + 600,
                {true, true, true, true, false}};
    }
};
class FakeHttp : public IHttpClient {
  public:
    std::string response = "[]", payload = "signed executable fixture";
    bool fail = false, corrupt = false;
    int calls = 0;
    HttpResponse get(const std::string &, size_t, std::atomic_bool * = nullptr) override {
        ++calls;
        if (fail)
            throw Error(ErrorCode::Network, "Offline");
        return {200, response};
    }
    void download(const Artifact &a, const fs::path &output, std::atomic_bool *cancel,
                  std::function<void(uint64_t, uint64_t)> progress) override {
        ++calls;
        if (cancel && cancel->load())
            throw Error(ErrorCode::Cancelled, "Cancelled");
        if (fail)
            throw Error(ErrorCode::Network, "Interrupted");
        atomic_write(output, corrupt ? "corrupt" : payload);
        progress(payload.size(), a.size);
    }
};
class FakeService : public platform::IServiceManager {
  public:
    platform::ServiceState state = platform::ServiceState::Running;
    std::optional<platform::ServiceError> error;
    bool installed = true, backend = true, stuck = false;
    int starts = 0, stops = 0;
    platform::Result<bool> available() override {
        if (!backend)
            return platform::Result<bool>::failure(platform::ServiceError::BackendUnavailable,
                                                   "No systemd");
        return platform::Result<bool>::success(true);
    }
    platform::Result<platform::ServiceInfo> inspect(const std::string &name) override {
        if (!backend)
            return platform::Result<platform::ServiceInfo>::failure(
                platform::ServiceError::BackendUnavailable, "No systemd");
        if (error)
            return platform::Result<platform::ServiceInfo>::failure(*error,
                                                                    "Injected service error");
        platform::ServiceInfo info;
        info.name = name;
        info.exists = installed;
        info.state = installed ? state : platform::ServiceState::NotInstalled;
        info.failed = state == platform::ServiceState::Failed;
        return platform::Result<platform::ServiceInfo>::success(info);
    }
    platform::Result<bool> request(const std::string &, platform::ServiceOperation op) override {
        if (error)
            return platform::Result<bool>::failure(*error, "Injected error");
        if (op == platform::ServiceOperation::Start) {
            ++starts;
            if (!stuck)
                state = platform::ServiceState::Running;
        }
        if (op == platform::ServiceOperation::Stop) {
            ++stops;
            if (!stuck)
                state = platform::ServiceState::Stopped;
        }
        return platform::Result<bool>::success(true);
    }
};
class FakeMaintenance : public IMaintenanceCoordinator {
    FakeService &service_;

  public:
    bool healthy = true, permitted = true, post_health = true, backup = true, migration = false,
         storage = true;
    int recovery_calls = 0;
    explicit FakeMaintenance(FakeService &service) : service_(service) {}
    MaintenanceReport preflight(const Manifest &, const Environment &) override {
        return {healthy, permitted, migration, backup, storage, "fixture"};
    }
    void request_graceful_shutdown() override {
        auto r = service_.request("nexoradb.service", platform::ServiceOperation::Stop);
        if (!r)
            throw Error(ErrorCode::RecoveryRequired, "Stop failed");
    }
    bool post_update_health() override { return post_health; }
    void recovery_required(const std::string &) override { ++recovery_calls; }
};
class FakeInstaller : public IInstallationProvider {
  public:
    bool fail_prepare = false, fail_activate = false, verified = true;
    int activated = 0;
    std::string name() const override { return "standalone"; }
    bool verify_prepared(const Json &) const override { return true; }
    bool service_matches(const platform::ServiceInfo &) const override { return true; }
    Json prepare(const Manifest &, const Artifact &, const fs::path &) override {
        if (fail_prepare)
            throw Error(ErrorCode::Io, "prepare");
        return {{"previous", "old"}, {"target", "new"}};
    }
    void activate(const Json &) override {
        if (fail_activate)
            throw Error(ErrorCode::Io, "activate");
        ++activated;
    }
    bool verify(const Json &) override { return verified; }
};
inline std::string staged(Fixture &f, Journal &journal, FakeHttp &http) {
    Controller c(http, journal, f.trust);
    Policy p;
    p.mode = UpdateMode::DownloadAndAsk;
    p.permissions = {true, true, false, false, false};
    auto r = c.stage(f.envelope(), "linux", f.env, p, f.temporary.path);
    return r.at("id");
}
inline std::string approved(Fixture &f, Journal &journal, FakeHttp &http) {
    auto id = staged(f, journal, http);
    Controller(http, journal, f.trust).approve(id, f.approval(f.envelope()), f.env);
    return id;
}
} // namespace nexora::lifecycle::test
