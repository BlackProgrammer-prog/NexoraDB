#include "Lifecycle.h"
#include <algorithm>
#include <map>
#include <queue>
#include <set>

namespace nexora::lifecycle {
namespace {
bool includes(const Json &values, const std::string &s) {
    return std::find(values.begin(), values.end(), s) != values.end();
}
Compatibility result(CompatibilityStatus s, std::string reason) { return {s, {std::move(reason)}}; }
} // namespace
Compatibility evaluate(const Manifest &m, const Artifact &a, const Environment &e) {
    auto &d = m.data;
    if (e.os.empty() || e.arch.empty() || e.provider.empty() || e.scope.empty())
        return result(CompatibilityStatus::InsufficientInformation,
                      "Installation inventory is incomplete");
    if (m.version <= e.installed)
        return result(CompatibilityStatus::Incompatible,
                      "Downgrade or same version is not an update");
    if (!includes(d.at("operating_systems"), e.os) || !includes(d.at("architectures"), e.arch) ||
        a.os != e.os || a.arch != e.arch || a.provider != e.provider)
        return result(CompatibilityStatus::UnsupportedEnvironment,
                      "Artifact/platform/provider mismatch");
    if (!d.at("python_versions").empty() &&
        (e.python.empty() || !includes(d.at("python_versions"), e.python)))
        return result(CompatibilityStatus::UnsupportedEnvironment,
                      "Python runtime not explicitly supported");
    if (!includes(d.at("upgrade_from"), e.installed.str())) {
        if (!d.at("intermediate_versions").empty())
            return result(CompatibilityStatus::IntermediateRequired,
                          "Explicit intermediate upgrade is required");
        return result(CompatibilityStatus::Incompatible,
                      "Installed version is not an approved upgrade source");
    }
    const auto &formats =
        d.contains("component_formats") ? d.at("component_formats") : d.at("formats");
    if (d.contains("component_formats"))
        for (const auto &[name, value] : e.formats.items())
            if (!formats.contains(name))
                return result(CompatibilityStatus::InsufficientInformation,
                              "No release compatibility contract for installed component: " + name);
    for (const auto &[name, contract] : formats.items()) {
        if (!e.formats.contains(name) || !e.formats.at(name).is_number_unsigned())
            return result(CompatibilityStatus::InsufficientInformation,
                          "Format inventory is incomplete");
        auto &readers = contract.at("read");
        if (std::find(readers.begin(), readers.end(), e.formats.at(name)) == readers.end())
            return result(CompatibilityStatus::Incompatible,
                          std::string("Cannot read installed ") + name + " format");
    }
    uint64_t required = d.at("minimum_free_bytes");
    if (e.available_bytes < std::max(required, a.size * 3))
        return result(CompatibilityStatus::Incompatible, "Insufficient disk space");
    if (d.at("backup_required").get<bool>() && !e.backup_verified && !e.backup_planned)
        return result(CompatibilityStatus::InsufficientInformation,
                      "Verified backup/recovery point required");
    // Stable, deterministic cohort; rollout selection is distinct from authorization.
    unsigned cohort =
        static_cast<unsigned>(std::stoul(sha256_bytes(e.scope).substr(0, 8), nullptr, 16) % 100);
    if (cohort >= d.at("rollout_percent").get<unsigned>())
        return result(CompatibilityStatus::ManualApprovalRequired,
                      "Outside release rollout cohort");
    if (!d.at("migrations").empty())
        return result(CompatibilityStatus::WithMigration, "Approved migration adapter required");
    for (const auto &[name, contract] : formats.items())
        if (contract.at("write") != e.formats.at(name))
            return result(CompatibilityStatus::Incompatible,
                          "Format change without migration plan");
    return result(
        CompatibilityStatus::Compatible,
        e.backup_planned && !e.backup_verified
            ? "Backup prerequisite pending; activation requires verified offline recovery point"
            : "Explicit compatibility contract satisfied");
}
std::vector<Version> plan_upgrade(const Version &start, const Version &target,
                                  const std::vector<Manifest> &releases) {
    std::queue<std::vector<Version>> queue;
    queue.push({start});
    std::set<std::string> seen{start.str()};
    while (!queue.empty()) {
        auto path = queue.front();
        queue.pop();
        if (path.back() == target)
            return path;
        for (auto &release : releases) {
            if (release.data.at("status") != "published" || release.version <= path.back() ||
                release.version > target || seen.contains(release.version.str()))
                continue;
            if (!includes(release.data.at("upgrade_from"), path.back().str()))
                continue;
            auto next = path;
            next.push_back(release.version);
            seen.insert(release.version.str());
            queue.push(std::move(next));
        }
    }
    throw Error(ErrorCode::Incompatible,
                "No explicitly supported upgrade path; an intermediate release may be missing");
}
std::string policy_action(const Policy &p, const Compatibility &c, const Version &current,
                          const Manifest &target) {
    if (p.mode == UpdateMode::Disabled || !p.permissions.check)
        return "disabled";
    if (c.status == CompatibilityStatus::WithMigration && p.permissions.migrate &&
        p.permissions.download && p.mode != UpdateMode::NotifyOnly)
        return "download_and_ask";
    if (p.mode == UpdateMode::NotifyOnly || !c.automatic_allowed())
        return "notify";
    if (!p.permissions.download)
        return "notify";
    if (p.mode == UpdateMode::AutoInstallPatch && p.auto_patch_opt_in && p.maintenance_window &&
        p.permissions.install && p.permissions.restart &&
        release_type(current, target.version) == "patch" && target.version.prerelease.empty() &&
        target.data.at("migrations").empty())
        return "auto_install";
    return "download_and_ask";
}
Approval Approval::parse(const Json &j) {
    try {
        auto &p = j.at("permissions");
        return {j.at("version"),
                j.at("artifact_digest"),
                j.at("scope"),
                j.at("migration_digest"),
                j.at("manifest_digest"),
                j.at("expires_at"),
                {p.value("check", false), p.value("download", false), p.at("install"),
                 p.at("restart"), p.value("migrate", false)}};
    } catch (const Json::exception &e) {
        throw Error(ErrorCode::Invalid, std::string("Invalid approval: ") + e.what());
    }
}
void Approval::verify(const Manifest &m, const Artifact &a, const Environment &e,
                      const Json &envelope, int64_t now) const {
    if (expires <= now)
        throw Error(ErrorCode::Expired, "Approval expired");
    if (version != m.version.str() || artifact_digest != a.digest || scope != e.scope ||
        migration_digest != sha256_bytes(m.data.at("migrations").dump()) ||
        manifest_digest != sha256_bytes(envelope.at("signed")))
        throw Error(ErrorCode::Permission,
                    "Approval does not match exact release, artifact, scope or migration plan");
    if (!permissions.install ||
        (m.data.at("restart_required").get<bool>() && !permissions.restart) ||
        (!m.data.at("migrations").empty() && !permissions.migrate))
        throw Error(ErrorCode::Permission, "Approval lacks required action permissions");
}
} // namespace nexora::lifecycle
