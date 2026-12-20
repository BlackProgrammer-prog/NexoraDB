#include "Fixtures.h"
#include "Installation.h"
#include "Migration.h"
#include <fstream>

namespace nexora::lifecycle::test {
TEST(InstallationInventory, EmbeddedOwnershipCannotAuthorizeMutation) {
    auto i = InstallationInventory::parse({{"schema", 1},
                                           {"provider", "uv"},
                                           {"version", "0.5.3"},
                                           {"scope", "/app/.venv"},
                                           {"owned_by_nexoradb", false},
                                           {"automatic_install", true}});
    EXPECT_FALSE(i.automatic_install);
}
TEST(InstallationInventory, ManagedOwnershipRequiresExactScopeInterpreterAndService) {
#ifndef _WIN32
    Temporary directory;
    auto root = directory.path;
    fs::create_directory(root / "versions");
    auto python = fs::canonical("/usr/bin/python3.10");
    Json settings = {{"provider", "pip"}, {"python", python.string()}};
    EXPECT_THROW(ManagedEnvironment::read(root, settings, false), Error);
    Json owner = {{"schema", 1},       {"owner", "nexoradb"},        {"scope", root.string()},
                  {"provider", "pip"}, {"service", "other.service"}, {"python", python.string()}};
    atomic_write(root / "installation.json", owner.dump());
    EXPECT_THROW(ManagedEnvironment::read(root, settings, false), Error);
    owner["service"] = "nexoradb.service";
    atomic_write(root / "installation.json", owner.dump());
    EXPECT_EQ(ManagedEnvironment::read(root, settings, false).python, python);
    owner["scope"] = "/some/other/application";
    atomic_write(root / "installation.json", owner.dump());
    EXPECT_THROW(ManagedEnvironment::read(root, settings, false), Error);
#endif
}
TEST(WheelClosure, EveryDependencyMustBeAuthenticatedAndPinned) {
    Fixture f;
    auto &a = f.document["artifacts"][0];
    a["provider"] = "pip";
    a["filename"] = "NexoraDataBase-0.5.4-py3-none-any.whl";
    EXPECT_THROW(f.manifest(), Error);
    f.document["python_environment"] = {{"schema", 1}, {"wheels", Json::array()}};
    auto m = f.manifest();
    EXPECT_EQ(release_wheels(m, m.artifacts[0]).size(), 1);
    f.document["python_environment"]["wheels"] =
        Json::array({{{"name", "dependency"},
                      {"version", "1.0"},
                      {"filename", "dependency-1.0-py3-none-any.whl"},
                      {"url", "https://files.pythonhosted.org/dependency.whl"},
                      {"sha256", std::string(64, 'a')},
                      {"size", 10}}});
    EXPECT_EQ(release_wheels(f.manifest(), f.manifest().artifacts[0]).size(), 2);
    f.document["python_environment"]["wheels"][0]["version"] = "1.0 --index-url evil";
    EXPECT_THROW(f.manifest(), Error);
}
TEST(StorageInventory, SupportedDoesNotMeanInstalledAndNoInventedFormats) {
    EXPECT_THROW(
        normalize_format_inventory({{"installed", false}, {"supported", {{"indexes", 3}}}}), Error);
    auto value = Json::parse(
        R"({"installed":true,"versions":{"manifest":1,"min_reader":3,"document_keys":1,"document_envelope":1,"indexes":3,"graph_storage":2,"graph_wal":2}})");
    auto normalized = normalize_format_inventory(value);
    EXPECT_EQ(normalized.at("indexes"), 3);
    EXPECT_FALSE(normalized.contains("vector"));
    EXPECT_FALSE(normalized.contains("protocol"));
    value["versions"].erase("graph_wal");
    EXPECT_THROW(normalize_format_inventory(value), Error);
}
TEST(ProcessRunner, ExplicitArgumentsSanitizedEnvironmentAndBounds) {
#ifndef _WIN32
    auto runner = process_runner();
    auto p =
        runner->run("/usr/bin/python3.10",
                    {"-I", "-c", "import os,sys;print(sys.argv[1]);print(os.getenv('PYTHONPATH'))",
                     "; echo do-not-execute"},
                    std::chrono::seconds(3));
    EXPECT_EQ(p.exit_code, 0);
    EXPECT_NE(p.output.find("; echo do-not-execute"), std::string::npos);
    EXPECT_NE(p.output.find("None"), std::string::npos);
    EXPECT_THROW(runner->run("/usr/bin/python3.10", {"-I", "-c", "print('x'*10000)"},
                             std::chrono::seconds(3), 100),
                 Error);
    EXPECT_TRUE(runner
                    ->run("/usr/bin/python3.10", {"-I", "-c", "import time;time.sleep(5)"},
                          std::chrono::seconds(1))
                    .timed_out);
#endif
}
class MetadataFixtureMigration : public IMigration {
  public:
    bool fail_once = false;
    int calls = 0;
    MigrationSpec specification() const override {
        return {
            "fixture-metadata", "1.0.0", {{"fixture", 1}}, {{"fixture", 2}}, {}, true, true, true};
    }
    void preflight(const MigrationContext &c) const override {
        auto j = read_json(c.inventory);
        if (j.at("fixture") != 1 && j.at("fixture") != 2)
            throw Error(ErrorCode::Incompatible, "Unexpected fixture metadata");
    }
    Json apply(MigrationContext &c) override {
        ++calls;
        atomic_write(c.inventory, Json{{"fixture", 2}}.dump());
        if (fail_once) {
            fail_once = false;
            throw Error(ErrorCode::Io, "Injected interruption after metadata publication");
        }
        return {{"inventory_digest", sha256(c.inventory)}};
    }
};
TEST(MigrationFramework, RegisteredHandlersAuthorizationAndIdempotentResume) {
#ifndef _WIN32
    Temporary directory;
    Journal journal(directory.path / "journal.json");
    journal.create("request", Json::object());
    auto path = directory.path / "inventory.json";
    atomic_write(path, Json{{"fixture", 1}}.dump());
    auto handler = std::make_shared<MetadataFixtureMigration>();
    MigrationRegistry registry;
    registry.add(handler);
    Json request = Json::array({{{"id", "fixture-metadata"},
                                 {"version", "1.0.0"},
                                 {"from", {{"fixture", 1}}},
                                 {"to", {{"fixture", 2}}},
                                 {"reversible", true},
                                 {"metadata_only", true}}});
    MigrationContext context{directory.path, path, journal, "request", Json::object()};
    EXPECT_THROW(registry.execute(request, {{"fixture", 1}}, context, false, false, false), Error);
    handler->fail_once = true;
    EXPECT_THROW(registry.execute(request, {{"fixture", 1}}, context, true, false, false), Error);
    EXPECT_EQ(read_json(path).at("fixture"), 2);
    EXPECT_EQ(
        journal.snapshot()["records"]["request"]["migrations"]["fixture-metadata@1.0.0"]["state"],
        "started");
    EXPECT_EQ(
        registry.execute(request, {{"fixture", 1}}, context, true, false, false).at("fixture"), 2);
    auto calls = handler->calls;
    registry.execute(request, {{"fixture", 1}}, context, true, false, false);
    EXPECT_EQ(handler->calls, calls);
    request[0]["to"]["fixture"] = 3;
    EXPECT_THROW(registry.plan(request, {{"fixture", 1}}), Error);
    MigrationRegistry empty;
    EXPECT_THROW(empty.plan(request, {{"fixture", 1}}), Error);
#endif
}
TEST(RecoveryJournal, CannotClearARecoveryMarkerWithoutEvidence) {
#ifndef _WIN32
    Temporary directory;
    Journal journal(directory.path / "journal.json");
    journal.create("request", {{"version", "0.5.4"}});
    journal.transition("request", Stage::RecoveryRequired);
    EXPECT_THROW(journal.recover_completed("request", Json::object()), Error);
    EXPECT_EQ(journal.snapshot()["records"]["request"]["state"], "recovery_required");
#endif
}
TEST(JournalRetention, BoundsEventsWithoutLosingReplayLedgerOrMetadataFloor) {
#ifndef _WIN32
    Temporary directory;
    Journal journal(directory.path / "journal.json", 128);
    journal.create("retained-request", Json::object());
    for (int i = 0; i < 140; ++i)
        journal.checkpoint("retained-request", "progress", {{"position", i}});
    auto state = journal.snapshot();
    EXPECT_LE(state.at("history").size(), 128);
    EXPECT_GT(state.at("history_truncated_events").get<size_t>(), 0);
    EXPECT_TRUE(state.at("records").contains("retained-request"));
    EXPECT_THROW(journal.create("retained-request", Json::object()), Error);
#endif
}
TEST(UpdaterConfiguration, RejectsNestedRuntimeStateBeforeInspectingRuntime) {
#ifndef _WIN32
    Temporary directory;
    auto runtime = directory.path / "runtime";
    fs::create_directories(runtime / "state/staging");
    auto config = directory.path / "updater.json";
    atomic_write(config, Json{{"schema", 1},
                              {"installation_root", runtime.string()},
                              {"state_directory", (runtime / "state").string()},
                              {"staging_directory", (runtime / "state/staging").string()}}
                             .dump());
    try {
        Configuration::read(config, false);
        FAIL() << "Nested runtime and mutable updater state must be rejected";
    } catch (const Error &e) {
        EXPECT_EQ(e.code, ErrorCode::Invalid);
    }
#endif
}
TEST(Staging, ExplicitRetryUsesNewRequestWithoutReusingApproval) {
#ifndef _WIN32
    Fixture fixture;
    FakeHttp http;
    Journal journal(fixture.temporary.path / "journal.json");
    http.fail = true;
    EXPECT_THROW(staged(fixture, journal, http), Error);
    auto first = journal.snapshot();
    auto previous = first.at("records").begin().key();
    http.fail = false;
    auto next = staged(fixture, journal, http);
    EXPECT_NE(next, previous);
    auto state = journal.snapshot();
    EXPECT_EQ(state["records"][previous]["state"], "failed");
    EXPECT_EQ(state["records"][next]["state"], "awaiting_approval");
    EXPECT_FALSE(state["records"][next].contains("authorization"));
#endif
}
} // namespace nexora::lifecycle::test
