#include "Fixtures.h"
#include <thread>

namespace nexora::lifecycle::test {
TEST(Version, PrecedenceAndMetadata) {
    std::vector<std::string> order = {"1.0.0-alpha", "1.0.0-alpha.1", "1.0.0-alpha.beta",
                                      "1.0.0-beta",  "1.0.0-beta.2",  "1.0.0-beta.11",
                                      "1.0.0-rc.1",  "1.0.0"};
    for (size_t i = 1; i < order.size(); ++i)
        EXPECT_LT(Version::parse(order[i - 1]), Version::parse(order[i]));
    EXPECT_EQ(Version::parse("1.2.3+one"), Version::parse("1.2.3+two"));
    EXPECT_EQ(release_type(Version::parse("1.2.3"), Version::parse("1.2.4")), "patch");
    EXPECT_EQ(release_type(Version::parse("1.2.3"), Version::parse("1.3.0")), "minor");
    EXPECT_EQ(release_type(Version::parse("1.2.3"), Version::parse("2.0.0")), "major");
}
TEST(Version, Invalid) {
    for (auto *s : {"", "1.0", "01.0.0", "1.0.0-01", "1.0.0-", "v1.0.0", "18446744073709551616.0.0",
                    "1.2.3+"})
        EXPECT_THROW(Version::parse(s), Error) << s;
}
TEST(Manifest, SignatureExpiryRevocationAndRollback) {
    Fixture f;
    auto env = f.envelope();
    EXPECT_EQ(verify_manifest(env, f.trust, now_seconds()).version.str(), "0.5.4");
    env["signed"] = env["signed"].get<std::string>() + " ";
    EXPECT_THROW(verify_manifest(env, f.trust, now_seconds()), Error);
    env = f.envelope();
    env["key_id"] = "revoked";
    EXPECT_THROW(verify_manifest(env, f.trust, now_seconds()), Error);
    f.document["expires_at"] = now_seconds() - 1;
    f.document["issued_at"] = now_seconds() - 100;
    EXPECT_THROW(verify_manifest(f.envelope(), f.trust, now_seconds()), Error);
}
TEST(Manifest, SequenceAndMalformed) {
    Fixture f;
    f.trust.minimum_sequence = 2;
    EXPECT_THROW(verify_manifest(f.envelope(), f.trust, now_seconds()), Error);
    f.trust.minimum_sequence = 1;
    f.trust.expires = 0;
    EXPECT_THROW(verify_manifest(f.envelope(), f.trust, now_seconds()), Error);
    f.document.erase("formats");
    EXPECT_THROW(f.manifest(), Error);
}
TEST(Manifest, UnsafeArtifactAndUnknownSchema) {
    Fixture f;
    f.document["artifacts"][0]["filename"] = "../escape";
    EXPECT_THROW(f.manifest(), Error);
    f.document["artifacts"][0]["filename"] = "server";
    f.document["schema_version"] = 2;
    EXPECT_THROW(f.manifest(), Error);
}
TEST(Compatibility, EnvironmentFormatsDiskAndBackup) {
    Fixture f;
    auto m = f.manifest();
    auto a = m.artifacts[0];
    EXPECT_TRUE(evaluate(m, a, f.env).automatic_allowed());
    auto e = f.env;
    e.python = "3.11";
    EXPECT_EQ(evaluate(m, a, e).status, CompatibilityStatus::UnsupportedEnvironment);
    e = f.env;
    e.os = "windows";
    EXPECT_EQ(evaluate(m, a, e).status, CompatibilityStatus::UnsupportedEnvironment);
    e = f.env;
    e.formats["storage"] = uint64_t(2);
    EXPECT_EQ(evaluate(m, a, e).status, CompatibilityStatus::Incompatible);
    e = f.env;
    e.formats.erase("catalog");
    EXPECT_EQ(evaluate(m, a, e).status, CompatibilityStatus::InsufficientInformation);
    e = f.env;
    e.available_bytes = 0;
    EXPECT_EQ(evaluate(m, a, e).status, CompatibilityStatus::Incompatible);
    e = f.env;
    e.backup_verified = false;
    EXPECT_EQ(evaluate(m, a, e).status, CompatibilityStatus::InsufficientInformation);
    e = f.env;
    e.installed = Version::parse("0.5.5");
    EXPECT_EQ(evaluate(m, a, e).status, CompatibilityStatus::Incompatible);
}
TEST(Compatibility, ExplicitPathsAndMigrations) {
    Fixture f;
    f.document["upgrade_from"] = {"0.5.2"};
    EXPECT_EQ(evaluate(f.manifest(), f.manifest().artifacts[0], f.env).status,
              CompatibilityStatus::Incompatible);
    f.document["intermediate_versions"] = {"0.5.2"};
    EXPECT_EQ(evaluate(f.manifest(), f.manifest().artifacts[0], f.env).status,
              CompatibilityStatus::IntermediateRequired);
    EXPECT_THROW(plan_upgrade(f.env.installed, Version::parse("0.5.4"), {f.manifest()}), Error);
    f.document["upgrade_from"] = {"0.5.3"};
    auto first = f.manifest();
    f.document["version"] = "0.6.0";
    f.document["upgrade_from"] = {"0.5.4"};
    auto second = f.manifest();
    EXPECT_EQ(plan_upgrade(f.env.installed, second.version, {first, second}).size(), 3);
    f.document["upgrade_from"] = {"0.5.3"};
    f.document["migrations"] = Json::array({{{"id", "index-v2"}, {"reversible", false}}});
    EXPECT_EQ(evaluate(f.manifest(), f.manifest().artifacts[0], f.env).status,
              CompatibilityStatus::WithMigration);
}
TEST(Policy, NoImplicitInstall) {
    Fixture f;
    auto m = f.manifest();
    auto c = evaluate(m, m.artifacts[0], f.env);
    Policy p;
    EXPECT_EQ(policy_action(p, c, f.env.installed, m), "disabled");
    p.permissions = {true, true, true, true, false};
    EXPECT_EQ(policy_action(p, c, f.env.installed, m), "notify");
    p.mode = UpdateMode::AutoInstallPatch;
    EXPECT_EQ(policy_action(p, c, f.env.installed, m), "download_and_ask");
    p.auto_patch_opt_in = true;
    p.maintenance_window = true;
    EXPECT_EQ(policy_action(p, c, f.env.installed, m), "auto_install");
    f.document["version"] = "0.6.0";
    EXPECT_EQ(policy_action(p, c, f.env.installed, f.manifest()), "download_and_ask");
}
TEST(Approval, EveryBindingAndPermissionIsRequired) {
    Fixture f;
    auto envelope = f.envelope();
    auto m = f.manifest();
    auto approval = f.approval(envelope);
    EXPECT_NO_THROW(approval.verify(m, m.artifacts[0], f.env, envelope, now_seconds()));
    for (auto *field : {"version", "artifact", "scope", "migration", "manifest", "expiry",
                        "restart", "install"}) {
        auto a = approval;
        std::string s = field;
        if (s == "version")
            a.version = "0.5.5";
        if (s == "artifact")
            a.artifact_digest = "changed";
        if (s == "scope")
            a.scope = "another-app";
        if (s == "migration")
            a.migration_digest = "changed";
        if (s == "manifest")
            a.manifest_digest = "changed";
        if (s == "expiry")
            a.expires = 0;
        if (s == "restart")
            a.permissions.restart = false;
        if (s == "install")
            a.permissions.install = false;
        EXPECT_THROW(a.verify(m, m.artifacts[0], f.env, envelope, now_seconds()), Error) << s;
    }
}
TEST(Providers, GithubAndPypiPublishIndependently) {
    FakeHttp http;
    http.response =
        R"([{"tag_name":"v0.5.4","draft":false,"prerelease":false,"body":"release","assets":[]},{"tag_name":"v0.6.0-rc.1","draft":false,"prerelease":true,"assets":[]}])";
    auto github = github_provider(http, "owner/repo");
    EXPECT_EQ(github->discover(false).size(), 1);
    EXPECT_EQ(github->discover(true).size(), 2);
    http.response =
        R"({"releases":{"0.5.3":[{"filename":"db.whl","url":"https://files.pythonhosted.org/db.whl","size":123,"digests":{"sha256":"abc"},"yanked":false}],"0.5.4":[]}})";
    auto pypi = pypi_provider(http, "NexoraDataBase");
    EXPECT_EQ(pypi->discover(false)[0].version.str(), "0.5.3");
    EXPECT_THROW(github_provider(http, "owner/repo;id"), Error);
    EXPECT_THROW(pypi_provider(http, "../bad"), Error);
}
TEST(Providers, OfflineFailureAndInvalidJson) {
#ifndef _WIN32
    Temporary tmp;
    FakeHttp http;
    auto provider = github_provider(http, "owner/repo");
    auto path = tmp.path / "cache.json";
    EXPECT_THROW(discover_cached(*provider, path, true, false), Error);
    auto first = discover_cached(*provider, path, false, false);
    EXPECT_FALSE(first["cached"].get<bool>());
    http.fail = true;
    EXPECT_TRUE(discover_cached(*provider, path, false, false)["cached"].get<bool>());
    http.fail = false;
    http.response = "not JSON";
    EXPECT_TRUE(discover_cached(*provider, path, false, false)["cached"].get<bool>());
    EXPECT_TRUE(discover_cached(*provider, path, true, false)["cached"].get<bool>());
    auto other = pypi_provider(http, "Other");
    EXPECT_THROW(discover_cached(*other, path, true, false), Error);
#endif
}
TEST(Downloader, RejectsUnapprovedHostsWithoutNetwork) {
    auto http = make_http_client(1, 0);
    for (auto *url :
         {"http://github.com/test", "https://127.0.0.1/private",
          "https://github.com@evil.example/a", "https://pypi.org:444/a", "file:///etc/passwd"})
        EXPECT_THROW(http->get(url, 1024), Error);
}
#ifndef _WIN32
TEST(Journal, AtomicStateTransitionsDuplicatesAndReplayProtection) {
    Fixture f;
    Journal journal(f.temporary.path / "journal.json");
    journal.create("a", Json::object());
    EXPECT_THROW(journal.create("a", Json::object()), Error);
    EXPECT_THROW(journal.transition("a", Stage::Approved), Error);
    journal.transition("a", Stage::CompatibilityChecked);
    EXPECT_EQ(Journal(journal.path()).snapshot()["records"]["a"]["state"], "compatibility_checked");
    auto m = f.manifest();
    journal.accept_metadata(m, "one");
    EXPECT_THROW(journal.accept_metadata(m, "two"), Error);
    f.document["sequence"] = 2;
    journal.accept_metadata(f.manifest(), "two");
    EXPECT_THROW(journal.accept_metadata(m, "one"), Error);
    FileLock lock(f.temporary.path / "exclusive");
    EXPECT_THROW(FileLock another(f.temporary.path / "exclusive"), Error);
}
TEST(Journal, RejectSymlinksAndMalformedState) {
#ifndef _WIN32
    Temporary tmp;
    atomic_write(tmp.path / "real", "{}");
    fs::create_symlink(tmp.path / "real", tmp.path / "link");
    EXPECT_THROW(atomic_write(tmp.path / "link", "changed"), Error);
    EXPECT_EQ(read_file(tmp.path / "real"), "{}");
    EXPECT_THROW(require_trusted_path(tmp.path / "link", false), Error);
    EXPECT_THROW(Journal(tmp.path / "real").snapshot(), Json::exception);
#endif
}
TEST(Staging, AwaitsExactApprovalAndRejectsDuplicate) {
    Fixture f;
    FakeHttp http;
    Journal journal(f.temporary.path / "journal.json");
    auto id = staged(f, journal, http);
    EXPECT_EQ(journal.snapshot()["records"][id]["state"], "awaiting_approval");
    EXPECT_THROW(staged(f, journal, http), Error);
    auto bad = f.approval(f.envelope());
    bad.scope = "another-env";
    Controller controller(http, journal, f.trust);
    EXPECT_THROW(controller.approve(id, bad, f.env), Error);
    EXPECT_EQ(journal.snapshot()["records"][id]["state"], "awaiting_approval");
    EXPECT_NO_THROW(controller.approve(id, f.approval(f.envelope()), f.env));
}
TEST(Staging, CorruptionAndInterruptionDoNotReachApproval) {
    for (bool corrupt : {true, false}) {
        Fixture f;
        FakeHttp http;
        http.corrupt = corrupt;
        http.fail = !corrupt;
        Journal journal(f.temporary.path / "journal.json");
        EXPECT_THROW(staged(f, journal, http), Error);
        auto j = journal.snapshot();
        EXPECT_EQ(j["records"].begin().value()["state"], "failed");
    }
}
TEST(Staging, CancellationAndNotifyOnlyNeverAuthorizeInstallation) {
    Fixture f;
    FakeHttp http;
    Journal journal(f.temporary.path / "journal.json");
    Controller controller(http, journal, f.trust);
    Policy policy;
    policy.mode = UpdateMode::NotifyOnly;
    policy.permissions = {true, true, false, false, false};
    EXPECT_THROW(controller.stage(f.envelope(), "linux", f.env, policy, f.temporary.path), Error);
    EXPECT_EQ(http.calls, 0);
    policy.mode = UpdateMode::DownloadAndAsk;
    std::atomic_bool cancelled{true};
    EXPECT_THROW(
        controller.stage(f.envelope(), "linux", f.env, policy, f.temporary.path, &cancelled),
        Error);
    auto state = journal.snapshot();
    EXPECT_EQ(state.at("records").begin().value().at("state"), "failed");
}
#endif
TEST(ServiceManager, StatesErrorsAndTimeout) {
    FakeService s;
    for (auto state : {platform::ServiceState::Running, platform::ServiceState::Stopped,
                       platform::ServiceState::Failed}) {
        s.state = state;
        EXPECT_TRUE(s.wait_for("db", state, std::chrono::milliseconds(1)));
    }
    s.installed = false;
    EXPECT_EQ(s.inspect("db").value->state, platform::ServiceState::NotInstalled);
    EXPECT_EQ(
        s.wait_for("db", platform::ServiceState::Running, std::chrono::milliseconds(1)).error->code,
        platform::ServiceError::NotFound);
    s.installed = true;
    s.state = platform::ServiceState::Starting;
    EXPECT_EQ(
        s.wait_for("db", platform::ServiceState::Running, std::chrono::milliseconds(2)).error->code,
        platform::ServiceError::Timeout);
    s.error = platform::ServiceError::PermissionDenied;
    EXPECT_EQ(s.inspect("db").error->code, platform::ServiceError::PermissionDenied);
    s.error.reset();
    s.backend = false;
    EXPECT_EQ(s.available().error->code, platform::ServiceError::BackendUnavailable);
}
TEST(ServiceManager, NamesAndConcurrentWorkerTransitions) {
    EXPECT_FALSE(platform::valid_service_name("db; reboot"));
    EXPECT_FALSE(platform::valid_service_name("../db"));
    EXPECT_TRUE(platform::valid_service_name("nexoradb.service"));
    auto a = std::make_shared<FakeService>(), b = std::make_shared<FakeService>();
    a->state = b->state = platform::ServiceState::Stopped;
    auto first =
        platform::transition_async(a, "db", platform::ServiceOperation::Start,
                                   platform::ServiceState::Running, std::chrono::milliseconds(50));
    auto second =
        platform::transition_async(b, "db", platform::ServiceOperation::Start,
                                   platform::ServiceState::Running, std::chrono::milliseconds(50));
    EXPECT_TRUE(first.get());
    EXPECT_TRUE(second.get());
    auto backend = platform::make_service_manager({"nexoradb.service"});
    EXPECT_FALSE(backend->request("arbitrary.service", platform::ServiceOperation::Stop));
}
} // namespace nexora::lifecycle::test
