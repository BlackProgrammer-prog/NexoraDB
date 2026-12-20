#include "Installation.h"
#include "Lifecycle.h"
#include <algorithm>

namespace nexora::lifecycle {
Json Controller::stage(const Json &envelope, const std::string &artifact_id,
                       const Environment &environment, const Policy &policy,
                       const fs::path &directory, std::atomic_bool *cancel) {
    FileLock operation(directory / "controller.lock");
    auto m = verify_manifest(envelope, trust_, now_seconds());
    auto it = std::find_if(m.artifacts.begin(), m.artifacts.end(),
                           [&](auto &a) { return a.id == artifact_id; });
    if (it == m.artifacts.end())
        throw Error(ErrorCode::Invalid, "Selected artifact not found");
    const auto &a = *it;
    auto compatibility = evaluate(m, a, environment);
    auto action = policy_action(policy, compatibility, environment.installed, m);
    if (action != "download_and_ask" && action != "auto_install")
        throw Error(ErrorCode::Permission, "Policy or compatibility does not allow staging");
    auto digest = sha256_bytes(envelope.at("signed"));
    journal_.accept_metadata(m, digest);
    auto base = digest.substr(0, 32) + "-" + a.id;
    auto id = base;
    auto snapshot = journal_.snapshot();
    std::string retry_of;
    for (unsigned attempt = 0; snapshot.at("records").contains(id); ++attempt) {
        const auto &prior = snapshot.at("records").at(id);
        bool safe = prior.at("state") == "failed" &&
                    (!prior.contains("previous_identity") || prior.value("recovered", false));
        if (!safe || attempt >= 1000)
            throw Error(
                ErrorCode::Conflict,
                "Existing request is not safely retryable; inspect its journal/recovery evidence");
        retry_of = id;
        id = base + "-retry-" + std::to_string(attempt + 1);
    }
    auto path = directory / (id + ".artifact");
    journal_.create(
        id, {{"envelope", envelope},
             {"artifact_id", a.id},
             {"artifact_path", path.string()},
             {"version", m.version.str()},
             {"artifact_digest", a.digest},
             {"scope", environment.scope},
             {"manifest_digest", digest},
             {"release_notes", m.data.at("changelog")},
             {"channel", m.data.at("channel")},
             {"requirements",
              {{"restart", m.data.at("restart_required")},
               {"backup", m.data.at("backup_required")},
               {"migration_count", m.data.at("migrations").size()}}},
             {"compatibility", {{"status", "compatible"}, {"reasons", compatibility.reasons}}},
             {"policy_action", action},
             {"retry_of", retry_of},
             {"migration_digest", sha256_bytes(m.data.at("migrations").dump())}});
    try {
        journal_.transition(id, Stage::CompatibilityChecked);
        journal_.transition(id, Stage::Downloading);
        if (notify_)
            notify_();
        auto last_progress = std::chrono::steady_clock::now();
        uint64_t last_bytes = 0;
        http_.download(a, path, cancel, [&](uint64_t received, uint64_t total) {
            auto now = std::chrono::steady_clock::now();
            if (now - last_progress >= std::chrono::seconds(1) ||
                (received == a.size && received != last_bytes)) {
                journal_.checkpoint(id, "download_progress",
                                    {{"downloaded_bytes", received}, {"total_bytes", total}});
                last_progress = now;
                last_bytes = received;
                if (notify_)
                    notify_();
            }
        });
        auto wheels = release_wheels(m, a);
        if (!wheels.empty()) {
            auto directory = fs::path(path.string() + ".wheels");
            if (!fs::create_directory(directory))
                throw Error(ErrorCode::Conflict, "Dependency staging directory already exists");
            fs::permissions(directory, fs::perms::owner_all);
            for (size_t i = 1; i < wheels.size(); ++i) {
                journal_.checkpoint(id, "dependency_download", {{"dependency", wheels[i].name}});
                http_.download(wheels[i].artifact, directory / wheels[i].artifact.filename, cancel,
                               [](uint64_t, uint64_t) {});
                if (sha256(directory / wheels[i].artifact.filename) != wheels[i].artifact.digest)
                    throw Error(ErrorCode::Untrusted, "Dependency artifact corruption");
            }
        }
        journal_.transition(id, Stage::Downloaded, {{"downloaded_bytes", a.size}});
        journal_.transition(id, Stage::Verifying);
        if (fs::file_size(path) != a.size || sha256(path) != a.digest)
            throw Error(ErrorCode::Untrusted, "Staged artifact integrity check failed");
        verify_manifest(envelope, trust_, now_seconds());
        journal_.transition(id, Stage::Verified, {{"verified_at", now_seconds()}});
        journal_.transition(id, Stage::Staged);
        journal_.transition(id, Stage::AwaitingApproval);
        if (notify_)
            notify_();
        // Even auto policy requires a separately authorized OS policy agent to
        // provision the approval. The unprivileged daemon cannot self-authorize.
        return journal_.snapshot().at("records").at(id);
    } catch (const std::exception &e) {
        journal_.transition(id, Stage::Failed, {{"error", e.what()}});
        throw;
    }
}
void Controller::approve(const std::string &id, const Approval &approval, const Environment &env) {
    auto record = journal_.snapshot().at("records").at(id);
    auto envelope = record.at("envelope");
    auto m = verify_manifest(envelope, trust_, now_seconds());
    auto it = std::find_if(m.artifacts.begin(), m.artifacts.end(),
                           [&](auto &a) { return a.id == record.at("artifact_id"); });
    if (it == m.artifacts.end())
        throw Error(ErrorCode::Invalid, "Missing approval artifact");
    approval.verify(m, *it, env, envelope, now_seconds());
    auto compatibility = evaluate(m, *it, env);
    if (!compatibility.automatic_allowed() &&
        !(compatibility.status == CompatibilityStatus::WithMigration &&
          approval.permissions.migrate))
        throw Error(ErrorCode::Incompatible, "Final compatibility check failed");
    journal_.transition(id, Stage::Approved, {{"approval_expires_at", approval.expires}});
}
} // namespace nexora::lifecycle
