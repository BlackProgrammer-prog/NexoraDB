#include "Fixtures.h"
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace nexora::lifecycle::test {
#ifndef _WIN32
class UpdateTests : public ::testing::Test {
  protected:
    Fixture f;
    FakeHttp http;
    Journal journal{f.temporary.path / "journal.json"};
    FakeService service;
    FakeInstaller installer;
    FakeMaintenance maintenance{service};
    Supervisor supervisor(std::function<void(const std::string &)> hook = {}) {
        return Supervisor(journal, f.trust, f.env, service, "nexoradb.service", installer,
                          maintenance, std::chrono::milliseconds(10), hook);
    }
};
TEST_F(UpdateTests, SuccessfulIndependentInstallationAndNoReplay) {
    auto id = approved(f, journal, http);
    supervisor().apply(id, f.approval(f.envelope()));
    auto record = journal.snapshot()["records"][id];
    EXPECT_EQ(record["state"], "completed");
    EXPECT_EQ(service.stops, 1);
    EXPECT_EQ(service.starts, 1);
    EXPECT_EQ(installer.activated, 1);
    EXPECT_THROW(supervisor().apply(id, f.approval(f.envelope())), Error);
    EXPECT_EQ(service.stops, 1);
}
TEST_F(UpdateTests, NoShutdownWithoutApproval) {
    auto id = staged(f, journal, http);
    EXPECT_THROW(supervisor().apply(id, f.approval(f.envelope())), Error);
    EXPECT_EQ(service.stops, 0);
    EXPECT_EQ(installer.activated, 0);
}
TEST_F(UpdateTests, ChangedArtifactRejectedBeforeShutdown) {
    auto id = approved(f, journal, http);
    auto record = journal.snapshot()["records"][id];
    atomic_write(record.at("artifact_path").get<std::string>(), "tampered");
    EXPECT_THROW(supervisor().apply(id, f.approval(f.envelope())), Error);
    EXPECT_EQ(service.stops, 0);
}
TEST_F(UpdateTests, MaintenanceRejectionNeverStopsDatabase) {
    auto id = approved(f, journal, http);
    maintenance.backup = false;
    EXPECT_THROW(supervisor().apply(id, f.approval(f.envelope())), Error);
    EXPECT_EQ(service.stops, 0);
    maintenance.backup = true;
    maintenance.migration = true;
    EXPECT_THROW(supervisor().apply(id, f.approval(f.envelope())), Error);
    EXPECT_EQ(service.stops, 0);
}
TEST_F(UpdateTests, ActivationFailurePreservesEvidenceWithoutClaimingRollback) {
    auto id = approved(f, journal, http);
    installer.fail_activate = true;
    EXPECT_THROW(supervisor().apply(id, f.approval(f.envelope())), Error);
    EXPECT_EQ(service.stops, 1);
    EXPECT_EQ(service.starts, 0);
    EXPECT_EQ(maintenance.recovery_calls, 1);
    auto record = journal.snapshot()["records"][id];
    EXPECT_EQ(record["state"], "recovery_required");
    EXPECT_FALSE(record["automatic_rollback"].get<bool>());
}
TEST_F(UpdateTests, HealthFailureNeverCommitsOrDowngradesData) {
    auto id = approved(f, journal, http);
    maintenance.post_health = false;
    EXPECT_THROW(supervisor().apply(id, f.approval(f.envelope())), Error);
    EXPECT_EQ(journal.snapshot()["records"][id]["state"], "recovery_required");
    EXPECT_EQ(installer.activated, 1);
    EXPECT_EQ(service.state, platform::ServiceState::Stopped);
    EXPECT_TRUE(journal.snapshot()["records"][id]["service_stopped_after_failure"].get<bool>());
}
TEST_F(UpdateTests, ShutdownTimeoutBlocksActivation) {
    auto id = approved(f, journal, http);
    service.stuck = true;
    EXPECT_THROW(supervisor().apply(id, f.approval(f.envelope())), Error);
    EXPECT_EQ(installer.activated, 0);
}
TEST_F(UpdateTests, UnresolvedEarlierInstallationBlocksEveryNewRequest) {
    auto id = approved(f, journal, http);
    journal.create("earlier", Json::object());
    journal.transition("earlier", Stage::RecoveryRequired);
    EXPECT_THROW(supervisor().apply(id, f.approval(f.envelope())), Error);
    EXPECT_EQ(service.stops, 0);
}
TEST_F(UpdateTests, MigrationPlansRequireAnImplementedRecoveryAdapter) {
    auto id = approved(f, journal, http);
    f.document["migrations"] = Json::array({{{"id", "irreversible"}, {"reversible", false}}});
    f.document["sequence"] = 2;
    journal.checkpoint(id, "fixture_migration_manifest", {{"envelope", f.envelope()}});
    auto authorization = f.approval(f.envelope());
    authorization.permissions.migrate = true;
    try {
        supervisor().apply(id, authorization);
        FAIL() << "Migration executor must reject an unsupported plan";
    } catch (const Error &e) {
        EXPECT_EQ(e.code, ErrorCode::Unsupported);
    }
    EXPECT_EQ(service.stops, 0);
    EXPECT_EQ(installer.activated, 0);
}
class CrashCheckpoints : public ::testing::TestWithParam<std::string> {};
TEST_P(CrashCheckpoints, RestartUsesPersistedStateAndRequiresRecovery) {
#ifndef _WIN32
    Fixture f;
    FakeHttp http;
    Journal journal(f.temporary.path / "journal.json");
    auto id = approved(f, journal, http);
    auto step = GetParam();
    pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        FakeService service;
        FakeInstaller installer;
        FakeMaintenance maintenance(service);
        Supervisor supervisor(journal, f.trust, f.env, service, "nexoradb.service", installer,
                              maintenance, std::chrono::milliseconds(10),
                              [&](const std::string &checkpoint) {
                                  if (checkpoint == step)
                                      _exit(42);
                              });
        try {
            supervisor.apply(id, f.approval(f.envelope()));
        } catch (...) {
            _exit(43);
        }
        _exit(44);
    }
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 42);
    EXPECT_EQ(journal.snapshot()["records"][id]["last_step"], step);
    FakeService service;
    FakeInstaller installer;
    FakeMaintenance maintenance(service);
    Supervisor recovery(journal, f.trust, f.env, service, "nexoradb.service", installer,
                        maintenance, std::chrono::milliseconds(10));
    recovery.reconcile_interrupted();
    EXPECT_EQ(journal.snapshot()["records"][id]["state"], "recovery_required");
    EXPECT_EQ(service.stops, 0);
    EXPECT_EQ(service.starts, 0);
    EXPECT_EQ(installer.activated, 0);
    EXPECT_THROW(recovery.apply(id, f.approval(f.envelope())), Error);
#endif
}
INSTANTIATE_TEST_SUITE_P(DurableCrashMatrix, CrashCheckpoints,
                         ::testing::Values("installation_started", "prepare_intent",
                                           "previous_version_preserved", "shutdown_intent",
                                           "database_stopped", "activation_intent",
                                           "new_version_activated", "start_intent",
                                           "health_verification_intent",
                                           "health_verification_passed"));
TEST_F(UpdateTests, EveryPreparationStateIsReconciledWithoutServiceMutation) {
    for (int stage = static_cast<int>(Stage::Discovered); stage <= static_cast<int>(Stage::Staged);
         ++stage) {
        auto id = "interrupted-" + std::to_string(stage);
        journal.create(id, Json::object());
        for (int i = 1; i <= stage; ++i)
            journal.transition(id, static_cast<Stage>(i));
    }
    supervisor().reconcile_interrupted();
    const auto snapshot = journal.snapshot();
    for (auto &record : snapshot.at("records"))
        EXPECT_EQ(record.at("state"), "failed");
    EXPECT_EQ(service.stops, 0);
    EXPECT_EQ(installer.activated, 0);
}
TEST(InstallationProviders, RejectIncompatibleInstallationOwnershipModels) {
    Temporary temp;
    for (auto *name : {"pip", "uv", "apt", "dnf", "container", "unknown"})
        EXPECT_THROW(installation_provider(name, temp.path), Error);
}
TEST(Standalone, VersionedActivationPreservesPreviousAndChecksDigest) {
#ifndef _WIN32
    Fixture f;
    auto root = f.temporary.path / "installation";
    fs::create_directories(root / "versions/old/bin");
    atomic_write(root / "versions/old/bin/nexoradb", "previous");
    fs::create_symlink("versions/old", root / "current");
    fs::path executable = "/bin/true"; // inert ELF fixture, never executed
    auto artifact = f.temporary.path / "artifact";
    fs::copy_file(executable, artifact);
    auto m = f.manifest();
    auto a = m.artifacts[0];
    a.digest = sha256(artifact);
    a.size = fs::file_size(artifact);
    auto provider = standalone_provider(root);
    auto prepared = provider->prepare(m, a, artifact);
    EXPECT_EQ(read_file(root / "versions/old/bin/nexoradb"), "previous");
    EXPECT_EQ(fs::read_symlink(root / "current"), "versions/old");
    provider->activate(prepared);
    EXPECT_TRUE(provider->verify(prepared));
    EXPECT_TRUE(fs::exists(root / "versions/old/bin/nexoradb"));
    atomic_write(root / prepared["target"].get<std::string>() / "bin/nexoradb", "corrupted");
    EXPECT_FALSE(provider->verify(prepared));
#endif
}
TEST(Standalone, WheelsCannotBeActivatedAsStandaloneExecutables) {
#ifndef _WIN32
    Fixture f;
    auto root = f.temporary.path / "installation";
    fs::create_directories(root / "versions/old/bin");
    atomic_write(root / "versions/old/bin/nexoradb", "previous");
    fs::create_symlink("versions/old", root / "current");
    auto artifact = f.temporary.path / "artifact.whl";
    atomic_write(artifact, "PK-wheel");
    auto m = f.manifest();
    auto a = m.artifacts[0];
    auto provider = standalone_provider(root);
    EXPECT_THROW(provider->prepare(m, a, artifact), Error);
    EXPECT_EQ(fs::read_symlink(root / "current"), "versions/old");
#endif
}
#else
TEST(WindowsUpdater, ExplicitlyRejectsUnsupportedJournalDurability) {
    Temporary directory;
    EXPECT_THROW(Journal(directory.path / "journal.json").snapshot(), Error);
}
#endif
} // namespace nexora::lifecycle::test
