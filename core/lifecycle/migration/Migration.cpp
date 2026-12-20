#include "Migration.h"
#include <set>

namespace nexora::lifecycle {
void MigrationRegistry::add(std::shared_ptr<IMigration> migration) {
    auto spec = migration->specification();
    Version::parse(spec.version);
    if (spec.id.empty() ||
        !handlers_.emplace(spec.id + "@" + spec.version, std::move(migration)).second)
        throw Error(ErrorCode::Invalid, "Duplicate/invalid registered migration");
}
std::vector<std::shared_ptr<IMigration>> MigrationRegistry::plan(const Json &requested,
                                                                 const Json &current) const {
    std::vector<std::shared_ptr<IMigration>> remaining, ordered;
    std::set<std::string> selected, done;
    Json formats = current;
    for (auto &request : requested) {
        auto key =
            request.at("id").get<std::string>() + "@" + request.at("version").get<std::string>();
        auto found = handlers_.find(key);
        if (found == handlers_.end())
            throw Error(ErrorCode::Unsupported, "No trusted migration registered: " + key);
        auto spec = found->second->specification();
        if (!selected.insert(key).second || request.at("from") != spec.from ||
            request.at("to") != spec.to || request.at("reversible") != spec.reversible ||
            request.at("metadata_only") != spec.metadata_only)
            throw Error(ErrorCode::Untrusted,
                        "Remote migration plan differs from trusted implementation");
        remaining.push_back(found->second);
    }
    while (!remaining.empty()) {
        bool progress = false;
        for (auto it = remaining.begin(); it != remaining.end();) {
            auto spec = (*it)->specification();
            bool dependencies = true;
            for (auto &dependency : spec.dependencies)
                if (!done.contains(dependency))
                    dependencies = false;
            if (!dependencies) {
                ++it;
                continue;
            }
            for (auto &[name, source] : spec.from.items())
                if (!formats.contains(name) || formats.at(name) != source)
                    throw Error(ErrorCode::Incompatible,
                                "Migration source format mismatch: " + spec.id);
            formats.update(spec.to);
            done.insert(spec.id + "@" + spec.version);
            ordered.push_back(*it);
            it = remaining.erase(it);
            progress = true;
        }
        if (!progress)
            throw Error(ErrorCode::Incompatible, "Missing or cyclic migration dependency");
    }
    return ordered;
}
Json MigrationRegistry::execute(const Json &requested, Json current, MigrationContext context,
                                bool authorized, bool backup, bool recovery_plan) const {
    if (!requested.empty() && !authorized)
        throw Error(ErrorCode::Permission, "Explicit migration authorization required");
    auto ordered = plan(requested, current);
    auto snapshot = context.journal.snapshot();
    auto record = snapshot.at("records").at(context.update_id);
    Json checkpoints = record.value("migrations", Json::object());
    for (auto &handler : ordered) {
        auto spec = handler->specification();
        auto key = spec.id + "@" + spec.version;
        if (!spec.reversible && (!backup || !recovery_plan))
            throw Error(ErrorCode::RecoveryRequired,
                        "Non-reversible migration requires verified backup and recovery plan");
        auto existing = checkpoints.value(key, Json::object());
        if (existing.value("state", "") == "completed") {
            current.update(spec.to);
            continue;
        }
        if (existing.value("state", "") == "started" && !spec.idempotent_resume)
            throw Error(ErrorCode::RecoveryRequired, "Migration cannot safely resume: " + key);
        context.checkpoint = existing.value("checkpoint", Json::object());
        handler->preflight(context);
        checkpoints[key] = {
            {"state", "started"}, {"from", spec.from}, {"to", spec.to}, {"at", now_seconds()}};
        context.journal.checkpoint(context.update_id, "migration_started",
                                   {{"migrations", checkpoints}});
        try {
            auto proof = handler->apply(context);
            current.update(spec.to);
            checkpoints[key] = {
                {"state", "completed"}, {"checkpoint", proof}, {"at", now_seconds()}};
            context.journal.checkpoint(context.update_id, "migration_completed",
                                       {{"migrations", checkpoints}});
        } catch (const std::exception &e) {
            checkpoints[key]["error"] = e.what();
            context.journal.checkpoint(context.update_id, "migration_failed",
                                       {{"migrations", checkpoints}});
            throw;
        }
    }
    return current;
}
} // namespace nexora::lifecycle
