#include "Supervisor.h"
#include "Terminal.h"
#include <algorithm>
#include <iostream>
#include <map>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace nexora::lifecycle;
using namespace nexora::updater;
namespace {
Json service_status() {
    auto service = nexora::platform::make_service_manager({"nexoradb.service"});
    auto available = service->available();
    if (!available)
        return {{"available", false},
                {"error", available.error->message},
                {"error_code", static_cast<int>(available.error->code)}};
    auto info = service->inspect("nexoradb.service");
    if (!info)
        return {{"available", true},
                {"error", info.error->message},
                {"error_code", static_cast<int>(info.error->code)}};
    return {{"available", true},
            {"name", info.value->name},
            {"exists", info.value->exists},
            {"state", nexora::platform::state_name(info.value->state)},
            {"failed", info.value->failed},
            {"startup", static_cast<int>(info.value->startup)},
            {"description", info.value->description}};
}
Json public_status(const Configuration &c, const Json &j) {
    Json records = Json::array();
    std::string last_error;
    for (const auto &record : j.at("records")) {
        Json r;
        for (auto *key : {"id", "version", "artifact_id", "artifact_digest", "manifest_digest",
                          "migration_digest", "scope", "compatibility", "release_notes", "channel",
                          "policy_action", "state", "last_step", "error", "downloaded_bytes",
                          "total_bytes", "approval_expires_at", "committed_at", "requirements"})
            if (record.contains(key))
                r[key] = record.at(key);
        if (record.contains("error"))
            last_error = record.at("error");
        records.push_back(r);
    }
    return {{"schema", 1},
            {"current_version", c.environment.installed.str()},
            {"updated_at", now_seconds()},
            {"updates", records},
            {"history", j.at("history")},
            {"last_error", last_error},
            {"maintenance_state", fs::exists(c.state_directory / "recovery-required.json")
                                      ? "recovery_required"
                                      : "idle"}};
}
void publish(const Configuration &c, Journal &journal) {
    auto view = public_status(c, journal.snapshot());
    for (auto &r : view["updates"])
        if (r.at("state") == "completed") {
            auto v = Version::parse(r.at("version"));
            if (v > Version::parse(view.at("current_version")))
                view["current_version"] = v.str();
        }
    // Export metadata only. Journal, signatures and approval contents stay private.
    view["history"] = Json::array();
    const auto snapshot = journal.snapshot();
    for (auto &event : snapshot.at("history"))
        view["history"].push_back(
            {{"id", event.at("id")}, {"step", event.at("step")}, {"at", event.at("at")}});
    auto path = c.state_directory / "status.json";
    atomic_write(path, view.dump());
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                              fs::perms::others_read);
}
} // namespace
void nexora::updater::publish_status(const Configuration &c, Journal &j) { publish(c, j); }
int main(int argc, char **argv) {
#ifndef _WIN32
    umask(0077);
#endif
    try {
        if (argc < 2)
            throw Error(ErrorCode::Invalid,
                        "Usage: nexora-updater "
                        "version|service-status|discover|status|stage|approve|apply|reconcile "
                        "[--config FILE] [--id ID] [--approval FILE]");
        std::string command = argv[1];
        std::map<std::string, std::string> options;
        for (int i = 2; i < argc; i += 2) {
            if (i + 1 >= argc || !std::string(argv[i]).starts_with("--") ||
                options.contains(argv[i]))
                throw Error(ErrorCode::Invalid, "Options require unique --name value pairs");
            options[argv[i]] = argv[i + 1];
        }
        auto option = [&](const std::string &key) -> std::string {
            auto it = options.find(key);
            if (it == options.end())
                throw Error(ErrorCode::Invalid, "Missing " + key);
            return it->second;
        };
        Json result;
        if (command.starts_with("update-"))
            return terminal_command(command, options);
        if (command == "version")
            result = {{"updater_version", NEXORA_LIFECYCLE_VERSION}, {"schema", 1}};
        else if (command == "service-status")
            result = service_status();
        else if (command == "discover") {
            auto http = make_http_client();
            auto source = option("--source");
            auto provider = source == "github"
                                ? github_provider(*http, "BlackProgrammer-prog/NexoraDB")
                            : source == "pypi" ? pypi_provider(*http, "NexoraDataBase")
                                               : nullptr;
            if (!provider)
                throw Error(ErrorCode::Invalid, "Source must be github or pypi");
            fs::path directory = option("--cache-dir");
            require_trusted_path(fs::absolute(directory).lexically_normal(), false, true);
            result =
                discover_cached(*provider, directory / (source + ".json"),
                                options["--offline"] == "true", options["--prerelease"] == "true");
            auto current = Version::parse(options.contains("--current-version")
                                              ? options.at("--current-version")
                                              : NEXORA_LIFECYCLE_VERSION);
            result["current_version"] = current.str();
            result["update_available"] = false;
            for (auto &release : result.at("releases")) {
                bool newer = Version::parse(release.at("version")) > current;
                release["newer_than_installed"] = newer;
                if (newer)
                    result["update_available"] = true;
            }
        } else if (command == "status" && options.contains("--view")) {
            auto path = fs::absolute(option("--view")).lexically_normal();
            require_trusted_path(path, false);
            result = read_json(path);
        } else {
            bool privileged = command == "approve" || command == "apply" ||
                              command == "apply-pending" || command == "reconcile";
            auto config = Configuration::read(option("--config"), privileged);
            if (command == "approve" || command == "apply" || command == "apply-pending") {
                if (config.policy.mode == UpdateMode::Disabled ||
                    config.policy.mode == UpdateMode::NotifyOnly ||
                    !config.policy.permissions.install || !config.policy.permissions.restart)
                    throw Error(ErrorCode::Permission,
                                "Host policy does not authorize installation and restart");
            }
            Journal journal(config.state_directory / "journal.json",
                            config.settings.value("history_retention_events", 10000));
            if (command == "status")
                result = public_status(config, journal.snapshot());
            else if (command == "stage") {
                auto http = make_http_client();
                Controller controller(*http, journal, config.trust,
                                      [&] { publish(config, journal); });
                try {
                    result = controller.stage(read_json(option("--envelope")), option("--artifact"),
                                              config.environment, config.policy,
                                              config.staging_directory);
                } catch (...) {
                    publish(config, journal);
                    throw;
                }
                publish(config, journal);
            } else if (command == "approve") {
                FileLock exclusive(config.state_directory / "installation.lock");
                if (fs::exists(config.state_directory / "pending.json")) {
                    auto previous = read_json(config.state_directory / "pending.json")
                                        .at("id")
                                        .get<std::string>();
                    if (journal.snapshot().at("records").at(previous).at("state") != "completed")
                        throw Error(
                            ErrorCode::Conflict,
                            "Previous installation request is pending or requires recovery");
                }
                fs::path path = option("--approval");
                require_trusted_path(path, true);
                auto approval = Approval::parse(read_json(path));
                auto http = make_http_client();
                Controller controller(*http, journal, config.trust);
                controller.approve(option("--id"), approval, config.environment);
                // Persist the exact local authorization in the root-owned journal.
                journal.checkpoint(option("--id"), "local_approval_recorded",
                                   {{"authorization", read_json(path)}});
                atomic_write(config.state_directory / "pending.json",
                             Json{{"schema", 1}, {"id", option("--id")}}.dump());
                publish(config, journal);
                result = {{"approved", option("--id")}};
            } else if (command == "apply" || command == "apply-pending" || command == "reconcile") {
                auto services = nexora::platform::make_service_manager({config.service});
                auto provider = config.managed ? managed_python_provider(*config.managed)
                                               : installation_provider(config.environment.provider,
                                                                       config.installation_root);
                auto maintenance = maintenance_adapter(config, services);
                Supervisor supervisor(journal, config.trust, config.environment, *services,
                                      config.service, *provider, *maintenance,
                                      config.service_timeout);
                try {
                    if (command == "reconcile")
                        supervisor.reconcile_interrupted();
                    else {
                        std::string id;
                        if (command == "apply-pending") {
                            require_trusted_path(config.state_directory / "pending.json", true);
                            auto request = read_json(config.state_directory / "pending.json");
                            if (request.at("schema") != 1)
                                throw Error(ErrorCode::Invalid,
                                            "Invalid pending installation request");
                            id = request.at("id");
                        } else
                            id = option("--id");
                        auto record = journal.snapshot().at("records").at(id);
                        supervisor.apply(id, Approval::parse(record.at("authorization")));
                    }
                } catch (...) {
                    publish(config, journal);
                    throw;
                }
                publish(config, journal);
                result = public_status(config, journal.snapshot());
            } else
                throw Error(ErrorCode::Invalid, "Unknown updater command");
        }
        std::cout << result.dump(2) << '\n';
        return 0;
    } catch (const Error &e) {
        std::cerr << Json{{"error", e.what()}, {"code", static_cast<int>(e.code)}}.dump() << '\n';
        return 1;
    } catch (const std::exception &e) {
        std::cerr << Json{{"error", e.what()}, {"code", "unexpected"}}.dump() << '\n';
        return 1;
    }
}
