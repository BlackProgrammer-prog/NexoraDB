#include "Supervisor.h"
#include <algorithm>

namespace nexora::updater {
Supervisor::Supervisor(Journal &j, Trust t, Environment e, platform::IServiceManager &s,
                       std::string name, IInstallationProvider &i, IMaintenanceCoordinator &m,
                       std::chrono::milliseconds timeout,
                       std::function<void(const std::string &)> hook)
    : journal_(j), trust_(std::move(t)), environment_(std::move(e)), services_(s),
      service_(std::move(name)), installer_(i), maintenance_(m), timeout_(timeout),
      failure_hook_(std::move(hook)) {}
void Supervisor::checkpoint(const std::string &id, const std::string &step, const Json &details) {
    journal_.checkpoint(id, step, details);
    if (failure_hook_)
        failure_hook_(step);
}
void Supervisor::apply(const std::string &id, const Approval &approval) {
    FileLock exclusive(journal_.path().parent_path() / "installation.lock");
    if (fs::exists(journal_.path().parent_path() / "recovery-required.json"))
        throw Error(ErrorCode::RecoveryRequired,
                    "A recovery marker must be resolved before another installation");
    const auto snapshot = journal_.snapshot();
    for (const auto &other : snapshot.at("records")) {
        auto state = parse_stage(other.at("state"));
        if (state == Stage::Installing || state == Stage::VerifyingInstallation ||
            state == Stage::RecoveryRequired)
            throw Error(ErrorCode::RecoveryRequired,
                        "An earlier update requires recovery before another installation");
    }
    auto record = snapshot.at("records").at(id);
    if (parse_stage(record.at("state")) != Stage::Approved)
        throw Error(ErrorCode::Permission, "Update is not approved or has already run");
    const auto envelope = record.at("envelope");
    auto m = verify_manifest(envelope, trust_, now_seconds());
    auto it = std::find_if(m.artifacts.begin(), m.artifacts.end(),
                           [&](auto &a) { return a.id == record.at("artifact_id"); });
    if (it == m.artifacts.end())
        throw Error(ErrorCode::Invalid, "Artifact missing from signed manifest");
    auto &a = *it;
    approval.verify(m, a, environment_, envelope, now_seconds());
    if (!approval.permissions.restart)
        throw Error(ErrorCode::Permission,
                    "Service installation always requires restart permission");
    journal_.accept_metadata(m, sha256_bytes(envelope.at("signed")));
    if (installer_.name() != environment_.provider || a.provider != installer_.name())
        throw Error(ErrorCode::Unsupported, "Installation provider mismatch");
    if (!m.data.at("migrations").empty()) {
        if (!migrations_)
            throw Error(ErrorCode::Unsupported, "No production migration registry configured");
        migrations_->plan(m.data.at("migrations"), environment_.formats);
    }
    auto compatibility = evaluate(m, a, environment_);
    if (!compatibility.automatic_allowed() &&
        !(compatibility.status == CompatibilityStatus::WithMigration && migrations_ &&
          approval.permissions.migrate))
        throw Error(ErrorCode::Incompatible, "Final compatibility could not be established");
    fs::path artifact = record.at("artifact_path").get<std::string>();
    require_trusted_path(artifact, false);
    if (fs::file_size(artifact) != a.size || sha256(artifact) != a.digest)
        throw Error(ErrorCode::Untrusted, "Approved artifact changed");
    maintenance_.set_target(m);
    auto report = maintenance_.preflight(m, environment_);
    if (!report.healthy || !report.permitted || report.migration_active ||
        !report.storage_compatible ||
        (m.data.at("backup_required").get<bool>() && !report.backup_verified &&
         !maintenance_.backup_planned()))
        throw Error(ErrorCode::RecoveryRequired,
                    "Maintenance preflight rejected: " + report.reason);
    auto existing = services_.inspect(service_);
    if (!existing || existing.value->state != platform::ServiceState::Running)
        throw Error(ErrorCode::Conflict, "Expected running database service before update");
    if (!installer_.service_matches(*existing.value))
        throw Error(ErrorCode::Permission,
                    "OS service does not use the delegated installation scope");
    journal_.transition(id, Stage::Installing);
    bool start_attempted = false;
    try {
        checkpoint(id, "installation_started",
                   {{"previous_version", environment_.installed.str()},
                    {"previous_formats", environment_.formats},
                    {"previous_identity", installer_.active_identity()}});
        checkpoint(id, "prepare_intent");
        installer_.set_progress([&](const std::string &step) { checkpoint(id, step); });
        auto prepared = installer_.prepare(m, a, artifact);
        checkpoint(id, "previous_version_preserved", {{"prepared", prepared}});
        if (!installer_.verify_prepared(prepared))
            throw Error(ErrorCode::Untrusted,
                        "Inactive runtime verification failed before shutdown");
        verify_manifest(envelope, trust_, now_seconds());
        approval.verify(m, a, environment_, envelope, now_seconds());
        auto latest = maintenance_.preflight(m, environment_);
        if (!latest.healthy || !latest.permitted || latest.migration_active ||
            !latest.storage_compatible)
            throw Error(ErrorCode::RecoveryRequired,
                        "Maintenance conditions changed during environment preparation");
        checkpoint(id, "shutdown_intent");
        maintenance_.request_graceful_shutdown();
        auto stopped = services_.wait_for(service_, platform::ServiceState::Stopped, timeout_);
        if (!stopped)
            throw Error(ErrorCode::RecoveryRequired,
                        "Database did not stop cleanly: " + stopped.error->message);
        checkpoint(id, "database_stopped");
        checkpoint(id, "backup_verification_intent");
        auto backup = maintenance_.after_shutdown(m, environment_, id);
        checkpoint(id, "backup_verified", {{"backup", backup}});
        if (!m.data.at("migrations").empty()) {
            MigrationContext context{database_, inventory_, journal_, id, Json::object()};
            environment_.formats = migrations_->execute(
                m.data.at("migrations"), environment_.formats, context,
                approval.permissions.migrate,
                report.backup_verified || backup.value("verified", false), recovery_plan_verified_);
        }
        // Recheck expiry after waiting; never activate with expired authorization.
        verify_manifest(envelope, trust_, now_seconds());
        approval.verify(m, a, environment_, envelope, now_seconds());
        if (!installer_.verify_prepared(prepared))
            throw Error(ErrorCode::Untrusted, "Prepared runtime changed before activation");
        checkpoint(id, "activation_intent");
        installer_.activate(prepared);
        checkpoint(id, "new_version_activated");
        if (!installer_.verify(prepared))
            throw Error(ErrorCode::Untrusted, "Activated version failed integrity verification");
        journal_.transition(id, Stage::VerifyingInstallation);
        checkpoint(id, "start_intent");
        start_attempted = true;
        auto started = services_.request(service_, platform::ServiceOperation::Start);
        if (!started)
            throw Error(ErrorCode::RecoveryRequired,
                        "Updated service start rejected: " + started.error->message);
        auto running = services_.wait_for(service_, platform::ServiceState::Running, timeout_);
        if (!running)
            throw Error(ErrorCode::RecoveryRequired,
                        "Updated service did not start: " + running.error->message);
        checkpoint(id, "health_verification_intent");
        if (!maintenance_.post_update_health())
            throw Error(ErrorCode::RecoveryRequired, "Post-update health verification failed");
        checkpoint(id, "health_verification_passed");
        journal_.transition(
            id, Stage::Completed,
            {{"committed_at", now_seconds()}, {"installed_version", m.version.str()}});
    } catch (const std::exception &e) {
        bool service_stopped = false;
        std::string protection_error;
        if (start_attempted) {
            try {
                checkpoint(id, "protection_shutdown_intent");
                maintenance_.request_graceful_shutdown();
                auto stopped =
                    services_.wait_for(service_, platform::ServiceState::Stopped, timeout_);
                service_stopped = static_cast<bool>(stopped);
                if (!stopped)
                    protection_error = stopped.error->message;
            } catch (const std::exception &stop_error) {
                protection_error = stop_error.what();
            }
        }
        journal_.transition(id, Stage::RecoveryRequired,
                            {{"error", e.what()},
                             {"automatic_rollback", false},
                             {"service_stopped_after_failure", service_stopped},
                             {"protection_error", protection_error}});
        maintenance_.recovery_required(e.what());
        throw;
    }
}
void Supervisor::reconcile_interrupted() {
    FileLock exclusive(journal_.path().parent_path() / "installation.lock");
    auto snapshot = journal_.snapshot();
    for (auto &[id, record] : snapshot.at("records").items()) {
        auto s = parse_stage(record.at("state"));
        if (s == Stage::Installing || s == Stage::VerifyingInstallation) {
            journal_.transition(
                id, Stage::RecoveryRequired,
                {{"error",
                  "Interrupted installation: inspect checkpoints and storage before recovery"},
                 {"automatic_rollback", false}});
            maintenance_.recovery_required("Interrupted update " + id);
        } else if (s >= Stage::Discovered && s <= Stage::Staged) {
            journal_.transition(
                id, Stage::Failed,
                {{"error", "Interrupted preparation; active installation was not changed"}});
        }
    }
}
void Supervisor::recover_verified(const std::string &id) {
    FileLock exclusive(journal_.path().parent_path() / "installation.lock");
    const auto snapshot = journal_.snapshot();
    const auto record = snapshot.at("records").at(id);
    if (record.at("state") != "recovery_required" || !record.contains("verified_at"))
        throw Error(ErrorCode::RecoveryRequired,
                    "No verifiable activated installation evidence; inspect and recover offline");
    for (const auto &other : snapshot.at("records"))
        if (other.at("id") != id &&
            (other.at("state") == "recovery_required" || other.at("state") == "installing" ||
             other.at("state") == "verifying_installation"))
            throw Error(ErrorCode::RecoveryRequired,
                        "Another unresolved update must be recovered first");
    auto manifest = verify_manifest(record.at("envelope"), trust_, record.at("verified_at"));
    auto running = services_.inspect(service_);
    if (!running || running.value->state != platform::ServiceState::Running ||
        !installer_.service_matches(*running.value))
        throw Error(ErrorCode::RecoveryRequired,
                    "Expected updated service is not running from the delegated scope");
    if (!maintenance_.supports_structured_recovery())
        throw Error(ErrorCode::Unsupported,
                    "Recovery clearance requires structured native health, not HTTP liveness");
    if (record.contains("previous_identity") && !record.at("previous_identity").empty() &&
        record.at("previous_identity") == installer_.active_identity() &&
        manifest.data.at("migrations").empty()) {
        auto previous = manifest;
        previous.version = Version::parse(record.at("previous_version"));
        previous.data["version"] = previous.version.str();
        Json formats = Json::object();
        for (auto &[name, value] : record.at("previous_formats").items())
            formats[name] = {{"read", {value}}, {"write", value}};
        previous.data["component_formats"] = formats;
        maintenance_.set_target(previous);
        if (!maintenance_.post_update_health())
            throw Error(ErrorCode::RecoveryRequired,
                        "Previous runtime/storage health could not be established");
        journal_.recover_aborted(id, {{"previous_runtime_verified", true},
                                      {"structured_health_verified", true},
                                      {"no_storage_migration", true},
                                      {"at", now_seconds()}});
    } else {
        if (!record.contains("prepared") || !installer_.verify(record.at("prepared")))
            throw Error(ErrorCode::Untrusted,
                        "Active executable/environment does not match prepared installation");
        for (const auto &migration : manifest.data.at("migrations")) {
            auto key = migration.at("id").get<std::string>() + "@" +
                       migration.at("version").get<std::string>();
            if (!record.contains("migrations") || !record.at("migrations").contains(key) ||
                record.at("migrations").at(key).at("state") != "completed")
                throw Error(ErrorCode::RecoveryRequired,
                            "Migration completion has not been established");
        }
        if (manifest.data.at("backup_required").get<bool>() &&
            !record.value("backup", Json::object()).value("verified", false))
            throw Error(ErrorCode::RecoveryRequired, "Persisted verified backup evidence required");
        maintenance_.set_target(manifest);
        if (!maintenance_.post_update_health())
            throw Error(ErrorCode::RecoveryRequired,
                        "Updated runtime/version/storage verification failed");
        journal_.recover_completed(id, {{"active_artifact_verified", true},
                                        {"structured_health_verified", true},
                                        {"migrations_complete", true},
                                        {"at", now_seconds()}});
    }
    // No stale snapshot or executable is restored. Only an already healthy exact target is
    // committed.
    auto marker = journal_.path().parent_path() / "recovery-required.json";
    if (fs::exists(marker)) {
        require_trusted_path(marker, false);
        fs::remove(marker);
        atomic_write(journal_.path().parent_path() / "recovery-cleared.json",
                     Json{{"id", id}, {"at", now_seconds()}}.dump());
    }
}
} // namespace nexora::updater
