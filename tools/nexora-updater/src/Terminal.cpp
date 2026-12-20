#include "Terminal.h"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <regex>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace nexora::updater {
namespace {
using Options = std::map<std::string, std::string>;
std::string option(const Options &o, const std::string &key, std::string fallback = "") {
    auto it = o.find(key);
    return it == o.end() ? fallback : it->second;
}
int exit_code(ErrorCode code) {
    switch (code) {
    case ErrorCode::Unsupported:
        return 20;
    case ErrorCode::Permission:
        return 21;
    case ErrorCode::Incompatible:
        return 22;
    case ErrorCode::Network:
    case ErrorCode::RateLimited:
    case ErrorCode::Offline:
        return 23;
    case ErrorCode::Untrusted:
    case ErrorCode::Expired:
    case ErrorCode::Rollback:
        return 24;
    case ErrorCode::RecoveryRequired:
        return 28;
    case ErrorCode::Invalid:
        return 29;
    default:
        return 27;
    }
}
Json empty_state() {
    return {{"schema", 1}, {"records", Json::object()}, {"history", Json::array()}};
}
Json state(const Configuration &c) {
    auto file = c.state_directory / "journal.json";
    return fs::exists(file) ? read_json(file) : empty_state();
}
Json redacted(const Json &j) {
    Json records = Json::array();
    for (auto &record : j.at("records")) {
        auto copy = record;
        if (record.contains("prepared")) {
            Json summary = Json::object();
            for (auto *key : {"previous", "target", "digest", "probe"})
                if (record.at("prepared").contains(key))
                    summary[key] = record.at("prepared").at(key);
            copy["prepared_summary"] = summary;
        }
        copy.erase("authorization");
        copy.erase("envelope");
        copy.erase("artifact_path");
        copy.erase("prepared");
        records.push_back(copy);
    }
    Json history = Json::array();
    for (auto &event : j.at("history"))
        history.push_back(
            {{"id", event.at("id")}, {"step", event.at("step")}, {"at", event.at("at")}});
    return {{"schema", 1},
            {"updates", records},
            {"history", history},
            {"history_truncated_events", j.value("history_truncated_events", uint64_t(0))}};
}
void refresh_inventory(Configuration &c, bool persist) {
    if (!c.settings.contains("health"))
        return;
    // Read once to obtain actual component inventory; then verify the complete contract.
    auto first = host_health(c, c.environment.installed.str());
    auto inventory = first.at("native").at("format_inventory");
    auto formats = normalize_format_inventory(inventory);
    auto checked = host_health(c, c.environment.installed.str(), formats);
    if (!checked.at("complete").get<bool>())
        throw Error(ErrorCode::Incompatible, "Native readiness or installed version checks failed");
    c.environment.formats = formats;
    if (persist) {
        auto path = c.state_directory / "native-inventory.json";
        atomic_write(path, inventory.dump());
        fs::permissions(path, fs::perms::group_read | fs::perms::others_read,
                        fs::perm_options::add);
    }
}
Json load_envelope(const Options &o, const Json &settings, const std::string &version,
                   IHttpClient &http) {
    Version::parse(version);
    auto explicit_file = option(o, "--envelope");
    if (!explicit_file.empty())
        return read_json(explicit_file);
    if (settings.contains("release_envelopes_directory")) {
        fs::path path = settings.at("release_envelopes_directory").get<std::string>();
        path /= (version + ".envelope.json");
        if (fs::exists(path))
            return read_json(path);
    }
    if (settings.contains("release_envelope_url")) {
        std::string url = settings.at("release_envelope_url");
        auto slot = url.find("{version}");
        if (slot == std::string::npos)
            throw Error(ErrorCode::Invalid, "Manifest URL must contain {version}");
        url.replace(slot, 9, version);
        return Json::parse(http.get(url, 2 * 1024 * 1024).body);
    }
    throw Error(
        ErrorCode::Untrusted,
        "No signed envelope source; provision release_envelopes_directory or release_envelope_url");
}
Artifact choose_artifact(const Manifest &m, const Configuration &c, const Options &o) {
    if (m.data.at("channel") == "prerelease" &&
        c.settings.value("update_channel", std::string("stable")) != "prerelease")
        throw Error(ErrorCode::Incompatible, "Host update channel does not allow prereleases");
    std::vector<Artifact> choices;
    for (auto &a : m.artifacts)
        if (a.provider == c.environment.provider && a.os == c.environment.os &&
            a.arch == c.environment.arch &&
            (option(o, "--artifact").empty() || option(o, "--artifact") == a.id))
            choices.push_back(a);
    if (choices.size() != 1)
        throw Error(ErrorCode::Incompatible,
                    "Exactly one authenticated artifact must match OS, architecture and provider; "
                    "specify --artifact if ambiguous");
    auto maximum = c.settings.value("download", Json::object())
                       .value("max_artifact_bytes", uint64_t(512) * 1024 * 1024);
    if (choices[0].size > maximum)
        throw Error(ErrorCode::Incompatible, "Artifact exceeds host download size policy");
    return choices[0];
}
std::unique_ptr<IReleaseProvider> source(IHttpClient &http, const std::string &name) {
    if (name == "github")
        return github_provider(http, "BlackProgrammer-prog/NexoraDB");
    if (name == "pypi")
        return pypi_provider(http, "NexoraDataBase");
    throw Error(ErrorCode::Invalid, "Unknown release source");
}
Json selected_record(const Json &j, const Options &o) {
    std::vector<Json> candidates;
    for (auto &record : j.at("records")) {
        if (!option(o, "--id").empty() && record.at("id") != option(o, "--id"))
            continue;
        if (!option(o, "--version").empty() && record.at("version") != option(o, "--version"))
            continue;
        if (record.at("state") == "awaiting_approval" || record.at("state") == "approved")
            candidates.push_back(record);
    }
    if (candidates.size() != 1)
        throw Error(ErrorCode::Conflict, "Select exactly one staged update with --id or --version");
    return candidates[0];
}
Json preview(const Json &record, const Manifest &m, const Artifact &a, const Configuration &c) {
    Json value = {{"id", record.at("id")},
                  {"version", m.version.str()},
                  {"scope", c.environment.scope},
                  {"artifact_digest", a.digest},
                  {"manifest_digest", sha256_bytes(record.at("envelope").at("signed"))},
                  {"migration_digest", sha256_bytes(m.data.at("migrations").dump())},
                  {"restart_required", true},
                  {"migrations", m.data.at("migrations")},
                  {"backup_required", m.data.at("backup_required")}};
    value["approval_binding"] = sha256_bytes(value.dump());
    return value;
}
} // namespace
int terminal_command(const std::string &command,
                     const std::map<std::string, std::string> &options) {
    try {
        auto inventory = Json::parse(option(options, "--inventory", "{}"));
        Json result;
        int code = 0;
        auto path = fs::path(option(options, "--config", "/etc/nexoradb/updater.json"));
        if (command == "update-check") {
            auto http = make_http_client(30, 1);
            auto provider = source(*http, option(options, "--source", "pypi"));
            auto cache_env = std::getenv("NEXORADB_RELEASE_CACHE_DIR");
            auto home = std::getenv("HOME");
            fs::path cache = cache_env ? cache_env
                                       : ((home ? std::string(home) : std::string("/tmp")) +
                                          "/.cache/nexoradb/releases");
            fs::create_directories(cache);
            require_trusted_path(fs::absolute(cache).lexically_normal(), false, true);
            auto releases = discover_cached(
                *provider, cache / (option(options, "--source", "pypi") + ".json"),
                option(options, "--offline") == "true", option(options, "--prerelease") == "true");
            auto installed = Version::parse(inventory.at("version"));
            Json available = Json::array();
            std::optional<Configuration> config;
            std::string diagnostic;
            try {
                if (fs::exists(path)) {
                    config = Configuration::read(path, false);
                    try {
                        refresh_inventory(*config, false);
                    } catch (const std::exception &e) {
                        diagnostic = std::string("Live health requires host authorization; using "
                                                 "persisted inventory: ") +
                                     e.what();
                    }
                }
            } catch (const std::exception &e) {
                diagnostic = e.what();
                config.reset();
            }
            if (config)
                installed = config->environment.installed;
            unsigned examined = 0;
            for (auto &release : releases.at("releases")) {
                if (Version::parse(release.at("version")) <= installed)
                    continue;
                auto entry = release;
                entry["installable"] = false;
                if (config && examined++ < 5) {
                    try {
                        auto envelope =
                            load_envelope(options, config->settings, release.at("version"), *http);
                        auto m = verify_manifest(envelope, config->trust, now_seconds());
                        if (m.version.str() != release.at("version"))
                            throw Error(ErrorCode::Untrusted,
                                        "Envelope version differs from discovered version");
                        auto a = choose_artifact(m, *config, options);
                        auto c = evaluate(m, a, config->environment);
                        entry["compatibility"] = {{"status", static_cast<int>(c.status)},
                                                  {"reasons", c.reasons}};
                        entry["signed_metadata"] = true;
                        entry["installable"] =
                            c.automatic_allowed() && (config->managed.has_value() ||
                                                      config->environment.provider == "standalone");
                        entry["requires_os_authorization"] = true;
                        if (!diagnostic.empty())
                            entry["live_check_warning"] = diagnostic;
                        entry["notes"] = m.data.at("changelog");
                    } catch (const std::exception &e) {
                        entry["verification_error"] = e.what();
                    }
                } else
                    entry["reason"] =
                        diagnostic.empty()
                            ? "Signed metadata and delegated server ownership are required"
                            : diagnostic;
                available.push_back(entry);
            }
            result = {{"schema", 1},
                      {"installed_version", installed.str()},
                      {"installation", inventory},
                      {"source", releases.at("source")},
                      {"cached", releases.at("cached")},
                      {"available", available},
                      {"update_available", !available.empty()}};
            code = available.empty() ? 10 : 11;
            if (config && !config->installation_inventory.empty())
                result["installation"] = config->installation_inventory;
            else if (!inventory.value("owned_by_nexoradb", false)) {
                auto kind = inventory.value("provider", "");
                result["recommended_command"] =
                    kind == "uv"    ? "Update NexoraDataBase through the owning uv project/lockfile"
                    : kind == "pip" ? "python -m pip install --upgrade NexoraDataBase"
                    : kind == "system" ? "Use the owning OS package manager"
                    : kind == "container"
                        ? "Rebuild the owning container image"
                        : "Identify the application/environment owner before changing dependencies";
            }
        } else if (command == "update-doctor") {
            result = {{"schema", 1},
                      {"installation", inventory},
                      {"updater_version", NEXORA_LIFECYCLE_VERSION},
                      {"ready_for_install", false},
                      {"journal_healthy", false}};
            auto services = platform::make_service_manager({"nexoradb.service"});
            auto available = services->available();
            result["service_manager"] = {{"available", static_cast<bool>(available)}};
            if (!available)
                result["service_manager"]["error"] = available.error->message;
            try {
                auto c = Configuration::read(path, false);
                auto j = state(c);
                if (j.at("schema") != 1 || !j.at("records").is_object() ||
                    !j.at("history").is_array())
                    throw Error(ErrorCode::Invalid, "Malformed update journal");
                result["journal_healthy"] = true;
                result["updates"] = redacted(j);
                result["disk_available_bytes"] = fs::space(c.installation_root).available;
                result["staging_directory"] = c.staging_directory.string();
                result["provider"] = c.environment.provider;
                result["provider_supported"] =
                    bool(c.managed) || c.environment.provider == "standalone";
                result["trust"] = {{"key_id", c.trust.key_id},
                                   {"expired", c.trust.expires <= now_seconds()},
                                   {"minimum_sequence", c.trust.minimum_sequence}};
                bool trust_valid =
                    !c.trust.key_id.empty() &&
                    std::regex_match(c.trust.public_key_hex, std::regex("[0-9a-fA-F]{64}")) &&
                    c.trust.expires > now_seconds();
                result["trust"]["configured"] = trust_valid;
                Json manifest_checks = Json::array();
                bool staged_valid = true;
                for (const auto &record : j.at("records"))
                    if (record.at("state") == "awaiting_approval" ||
                        record.at("state") == "approved") {
                        try {
                            auto m = verify_manifest(record.at("envelope"), c.trust, now_seconds());
                            if (m.sequence < j.value("sequence", uint64_t(0)))
                                throw Error(ErrorCode::Rollback,
                                            "Staged metadata is below the journal sequence floor");
                            manifest_checks.push_back({{"id", record.at("id")}, {"valid", true}});
                        } catch (const std::exception &e) {
                            staged_valid = false;
                            manifest_checks.push_back(
                                {{"id", record.at("id")}, {"valid", false}, {"error", e.what()}});
                        }
                    }
                result["manifest_validity"] = manifest_checks;
                bool recovery = fs::exists(c.state_directory / "recovery-required.json");
                for (auto &r : j.at("records"))
                    if (r.at("state") == "recovery_required" || r.at("state") == "installing" ||
                        r.at("state") == "verifying_installation")
                        recovery = true;
                result["recovery_required"] = recovery;
                result["formats"] = c.environment.formats;
                result["permissions"] = {{"install", c.policy.permissions.install},
                                         {"restart", c.policy.permissions.restart},
                                         {"migrate", c.policy.permissions.migrate}};
                if (c.settings.contains("health")) {
                    refresh_inventory(c, false);
                    result["health"] =
                        host_health(c, c.environment.installed.str(), c.environment.formats);
                }
                auto running = services->inspect(c.service);
                if (running)
                    result["service_state"] = platform::state_name(running.value->state);
                auto provider =
                    c.managed ? managed_python_provider(*c.managed)
                              : installation_provider(c.environment.provider, c.installation_root);
                bool scope_matches = running && provider->service_matches(*running.value);
                result["service_scope_matches"] = scope_matches;
                result["ready_for_install"] =
                    available && running && scope_matches &&
                    running.value->state == platform::ServiceState::Running && !recovery &&
                    trust_valid && staged_valid && c.policy.permissions.install &&
                    c.policy.permissions.restart && c.settings.contains("health") &&
                    result["health"].at("complete").get<bool>();
                code = recovery ? 28 : result["ready_for_install"].get<bool>() ? 0 : 20;
            } catch (const std::exception &e) {
                result["configuration_error"] = e.what();
                code = 20;
            }
        } else if (command == "update-status" || command == "update-history" ||
                   (command == "update-recover" && option(options, "--complete") != "true")) {
            // Inspection must still work when the active runtime cannot import.
            Json settings;
            try {
                settings = fs::exists(path) ? read_json(path) : Json::object();
            } catch (const Error &e) {
                if (e.code != ErrorCode::Permission)
                    throw;
                settings = Json::object(); // Public default status remains readable without the
                                           // private host config.
            }
            fs::path directory =
                settings.value("state_directory", std::string("/var/lib/nexoradb-updates"));
            try {
                auto journal = fs::exists(directory / "journal.json")
                                   ? read_json(directory / "journal.json")
                                   : empty_state();
                result = redacted(journal);
            } catch (const Error &e) {
                if (e.code != ErrorCode::Permission || !fs::exists(directory / "status.json"))
                    throw;
                result = read_json(directory / "status.json");
            }
            result["current_version"] = inventory.value("version", std::string("unknown"));
            result["recovery_required"] = fs::exists(directory / "recovery-required.json");
            if (settings.contains("installation_root")) {
                fs::path root = settings.at("installation_root").get<std::string>();
                if (fs::is_symlink(fs::symlink_status(root / "current")))
                    result["current_link"] = fs::read_symlink(root / "current").string();
                if (fs::exists(root / "current/release.json"))
                    result["current_version"] =
                        read_json(root / "current/release.json").at("version");
            }
            if (command == "update-recover")
                result["action"] = "Inspect active link, backup and checkpoints. --complete "
                                   "verifies the exact active target or the unchanged healthy "
                                   "previous environment; it never restores data.";
        } else {
            bool install = command == "update-install" && option(options, "--preview") != "true";
            bool clearance = command == "update-recover" && option(options, "--complete") == "true";
            auto c = Configuration::read(path, install || clearance);
            auto j = state(c);
            if (command == "update-download") {
                if (!c.environment.backup_planned && c.settings.contains("backup") &&
                    !c.environment.backup_verified)
                    throw Error(ErrorCode::RecoveryRequired,
                                "Configure creation of a fresh offline backup or verify an "
                                "existing recovery point");
                refresh_inventory(c, true);
                auto limits = c.settings.value("download", Json::object());
                auto http = make_http_client(limits.value("timeout_seconds", 60),
                                             limits.value("retries", 2));
                std::vector<std::string> candidates;
                auto target = option(options, "--version");
                if (!target.empty())
                    candidates.push_back(target);
                else if (!option(options, "--envelope").empty())
                    candidates.push_back(verify_manifest(read_json(option(options, "--envelope")),
                                                         c.trust, now_seconds())
                                             .version.str());
                else {
                    auto provider =
                        source(*http, c.settings.value("release_source", std::string("pypi")));
                    auto releases = provider->discover(false);
                    std::sort(releases.begin(), releases.end(),
                              [](auto &a, auto &b) { return a.version > b.version; });
                    for (auto &r : releases)
                        if (r.version > c.environment.installed && candidates.size() < 10)
                            candidates.push_back(r.version.str());
                }
                std::optional<Json> envelope;
                std::optional<Artifact> artifact;
                std::string last_error;
                ErrorCode last_code = ErrorCode::Incompatible;
                for (auto &version : candidates) {
                    try {
                        auto e = load_envelope(options, c.settings, version, *http);
                        auto m = verify_manifest(e, c.trust, now_seconds());
                        if (m.version.str() != version)
                            throw Error(ErrorCode::Untrusted,
                                        "Requested version does not match signed manifest");
                        auto a = choose_artifact(m, c, options);
                        auto compatible = evaluate(m, a, c.environment);
                        if (!compatible.automatic_allowed())
                            throw Error(ErrorCode::Incompatible, compatible.reasons.at(0));
                        envelope = e;
                        artifact = a;
                        break;
                    } catch (const Error &e) {
                        last_code = e.code;
                        last_error = e.what();
                    } catch (const std::exception &e) {
                        last_code = ErrorCode::Invalid;
                        last_error = e.what();
                    }
                }
                if (!envelope)
                    throw Error(last_code,
                                "No explicitly compatible authenticated release: " + last_error);
                Journal journal(c.state_directory / "journal.json",
                                c.settings.value("history_retention_events", 10000));
                Controller controller(*http, journal, c.trust, [&] {
                    publish_status(c, journal);
                    auto snapshot = journal.snapshot();
                    for (auto &r : snapshot.at("records"))
                        if (r.at("state") == "downloading")
                            std::cerr << Json{{"event", "download_progress"},
                                              {"id", r.at("id")},
                                              {"downloaded_bytes",
                                               r.value("downloaded_bytes", uint64_t(0))}}
                                             .dump()
                                      << '\n';
                });
                try {
                    result = controller.stage(*envelope, artifact->id, c.environment, c.policy,
                                              c.staging_directory);
                } catch (...) {
                    publish_status(c, journal);
                    throw;
                }
                publish_status(c, journal);
                result.erase("envelope");
                result.erase("artifact_path");
            } else if (command == "update-install") {
                refresh_inventory(c, install);
                auto record = selected_record(j, options);
                auto envelope = record.at("envelope");
                auto m = verify_manifest(envelope, c.trust, now_seconds());
                auto a = choose_artifact(m, c, Options{{"--artifact", record.at("artifact_id")}});
                auto compatible = evaluate(m, a, c.environment);
                if (!compatible.automatic_allowed())
                    throw Error(ErrorCode::Incompatible,
                                "Installation compatibility checks failed");
                if (c.policy.mode == UpdateMode::Disabled ||
                    c.policy.mode == UpdateMode::NotifyOnly || !c.policy.permissions.install ||
                    !c.policy.permissions.restart)
                    throw Error(ErrorCode::Permission,
                                "Host policy does not authorize installation/restart");
                result = preview(record, m, a, c);
                if (install) {
                    if (option(options, "--approval-binding") != result.at("approval_binding"))
                        throw Error(ErrorCode::Permission,
                                    "Exact preview binding changed or was not confirmed");
                    Approval approval{m.version.str(),
                                      a.digest,
                                      c.environment.scope,
                                      sha256_bytes(m.data.at("migrations").dump()),
                                      sha256_bytes(envelope.at("signed")),
                                      std::min(now_seconds() + 300, m.expires),
                                      {true, true, true, true,
                                       option(options, "--allow-migrations") == "true" &&
                                           c.policy.permissions.migrate}};
                    Journal journal(c.state_directory / "journal.json",
                                    c.settings.value("history_retention_events", 10000));
                    auto http = make_http_client();
                    Controller controller(*http, journal, c.trust);
                    if (record.at("state") == "awaiting_approval")
                        controller.approve(record.at("id"), approval, c.environment);
                    journal.checkpoint(record.at("id"), "terminal_exact_approval",
                                       {{"authorization",
                                         {{"version", approval.version},
                                          {"artifact_digest", approval.artifact_digest},
                                          {"scope", approval.scope},
                                          {"migration_digest", approval.migration_digest},
                                          {"manifest_digest", approval.manifest_digest},
                                          {"expires_at", approval.expires},
                                          {"permissions",
                                           {{"install", true},
                                            {"restart", true},
                                            {"migrate", approval.permissions.migrate}}}}}});
                    auto services = platform::make_service_manager({c.service});
                    auto provider = c.managed ? managed_python_provider(*c.managed)
                                              : installation_provider(c.environment.provider,
                                                                      c.installation_root);
                    auto maintenance = maintenance_adapter(c, services);
                    Supervisor supervisor(journal, c.trust, c.environment, *services, c.service,
                                          *provider, *maintenance, c.service_timeout);
                    try {
                        supervisor.apply(record.at("id"), approval);
                    } catch (...) {
                        publish_status(c, journal);
                        throw;
                    }
                    publish_status(c, journal);
                    result = redacted(journal.snapshot());
                }
            } else if (clearance) {
                auto id = option(options, "--id");
                if (id.empty())
                    throw Error(ErrorCode::Invalid, "Recovery completion requires --id");
                Journal journal(c.state_directory / "journal.json",
                                c.settings.value("history_retention_events", 10000));
                auto services = platform::make_service_manager({c.service});
                auto provider =
                    c.managed ? managed_python_provider(*c.managed)
                              : installation_provider(c.environment.provider, c.installation_root);
                auto maintenance = maintenance_adapter(c, services);
                Supervisor supervisor(journal, c.trust, c.environment, *services, c.service,
                                      *provider, *maintenance, c.service_timeout);
                supervisor.recover_verified(id);
                publish_status(c, journal);
                result = redacted(journal.snapshot());
            } else
                throw Error(ErrorCode::Invalid, "Unknown terminal update command");
        }
        result["exit_code"] = code;
        std::cout << result.dump(2) << '\n';
        return code;
    } catch (const Error &e) {
        auto code = exit_code(e.code);
        std::cout << Json{{"error", e.what()}, {"exit_code", code}}.dump() << '\n';
        return code;
    } catch (const std::exception &e) {
        std::cout << Json{{"error", e.what()}, {"exit_code", 29}}.dump() << '\n';
        return 29;
    }
}
} // namespace nexora::updater
