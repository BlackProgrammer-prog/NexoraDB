#include "Installation.h"
#include <algorithm>
#include <regex>
#include <set>

namespace nexora::lifecycle {
InstallationInventory InstallationInventory::parse(const Json &j) {
    if (j.at("schema") != 1)
        throw Error(ErrorCode::Invalid, "Unknown installation inventory schema");
    InstallationInventory i;
    i.data = j;
    i.provider = j.at("provider");
    i.version = j.at("version");
    Version::parse(i.version);
    i.scope = j.at("scope");
    i.managed = j.at("owned_by_nexoradb");
    i.automatic_install = j.value("automatic_install", false);
    i.reason = j.value("reason", std::string());
    if (!i.managed)
        i.automatic_install = false;
    return i;
}
InstallationInventory inspect_python(IProcessRunner &runner, const fs::path &interpreter,
                                     const fs::path &helper) {
    if (!interpreter.is_absolute())
        throw Error(ErrorCode::Invalid, "Python interpreter must be explicit");
    auto args = helper.empty() ? std::vector<std::string>{"-I", "-B", "-m", "nexoradb.maintenance",
                                                          "inventory"}
                               : std::vector<std::string>{"-I", "-B", helper.string(), "inventory"};
    auto p = runner.run(interpreter, args, std::chrono::seconds(30));
    require_process(p, "Installation inventory");
    return InstallationInventory::parse(Json::parse(p.output));
}
ManagedEnvironment ManagedEnvironment::read(const fs::path &root, const Json &settings,
                                            bool privileged) {
    ManagedEnvironment c;
    c.root = root;
    c.require_root_owner = privileged;
    c.provider = settings.at("provider");
    if (c.provider != "pip" && c.provider != "uv")
        throw Error(ErrorCode::Unsupported, "Unknown managed Python provider");
    c.python = settings.at("python").get<std::string>();
    c.helper = settings.value("probe_helper", std::string());
    if (!c.helper.empty())
        require_trusted_path(c.helper, privileged);
    require_trusted_path(fs::canonical(c.python), privileged); // canonical interpreter, not PATH
    if (!c.python.is_absolute() || c.python != fs::canonical(c.python))
        throw Error(ErrorCode::Permission, "Configure the canonical Python executable");
    require_trusted_path(root, privileged, true);
    auto ownership = root / "installation.json";
    require_trusted_path(ownership, privileged);
    auto owner = read_json(ownership);
    if (owner.at("schema") != 1 || owner.at("owner") != "nexoradb" ||
        owner.at("scope") != root.string() || owner.at("provider") != c.provider ||
        owner.at("service") != "nexoradb.service" || owner.at("python") != c.python.string())
        throw Error(ErrorCode::Permission,
                    "Managed ownership/service binding does not match installation");
    if (c.provider == "uv") {
        c.uv = settings.at("uv").get<std::string>();
        require_trusted_path(c.uv, privileged);
        if (c.uv != fs::canonical(c.uv))
            throw Error(ErrorCode::Permission, "Configure canonical uv executable");
    }
    if (privileged && fs::exists(root / "current")) {
        auto active = fs::canonical(root / "current"), versions = fs::canonical(root / "versions");
        auto relative = active.lexically_relative(versions);
        if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
            throw Error(ErrorCode::Permission, "Active environment escapes managed versions");
        require_trusted_path(active, true, true);
        for (auto &entry : fs::recursive_directory_iterator(active)) {
            if (entry.is_symlink())
                require_trusted_path(fs::canonical(entry.path()), true, entry.is_directory());
            else
                require_trusted_path(entry.path(), true, entry.is_directory());
        }
    }
    c.process_timeout = std::chrono::seconds(settings.value("process_timeout_seconds", 300));
    if (c.process_timeout.count() < 1 || c.process_timeout > std::chrono::minutes(30))
        throw Error(ErrorCode::Invalid, "Invalid environment preparation timeout");
    return c;
}
std::vector<Wheel> release_wheels(const Manifest &m, const Artifact &a) {
    if (a.provider != "pip" && a.provider != "uv")
        return {};
    const auto &plan = m.data.at("python_environment");
    if (plan.at("schema") != 1)
        throw Error(ErrorCode::Invalid, "Unsupported managed runtime manifest");
    std::vector<Wheel> wheels{{"NexoraDataBase", m.version.str(), a}};
    for (auto &entry : plan.at("wheels")) {
        Artifact dependency{
            entry.at("filename"), entry.at("url"),      entry.at("sha256"), a.os, a.arch,
            a.provider,           entry.at("filename"), entry.at("size")};
        wheels.push_back({entry.at("name"), entry.at("version"), std::move(dependency)});
    }
    if (wheels.size() > 256)
        throw Error(ErrorCode::Invalid, "Too many dependency wheels");
    std::set<std::string> names, files;
    uint64_t size = 0;
    for (auto &w : wheels) {
        auto name = w.name;
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return char(std::tolower(c)); });
        name = std::regex_replace(name, std::regex("[-_.]+"), "-");
        if (!std::regex_match(w.name, std::regex("[A-Za-z0-9][A-Za-z0-9_.-]{0,127}")) ||
            !std::regex_match(w.version, std::regex("[A-Za-z0-9][A-Za-z0-9.!+_-]{0,127}")) ||
            !names.insert(name).second || !files.insert(w.artifact.filename).second)
            throw Error(ErrorCode::Invalid, "Invalid or duplicate pinned wheel requirement");
        if (w.artifact.filename != fs::path(w.artifact.filename).filename() ||
            !w.artifact.filename.ends_with(".whl") ||
            !std::regex_match(w.artifact.filename, std::regex("[A-Za-z0-9_.+-]+\\.whl")) ||
            !std::regex_match(w.artifact.digest, std::regex("[0-9a-f]{64}")) ||
            !w.artifact.url.starts_with("https://") || w.artifact.size == 0 ||
            w.artifact.size > 1024ULL * 1024 * 1024)
            throw Error(ErrorCode::Invalid, "Invalid authenticated wheel artifact");
        size += w.artifact.size;
    }
    if (size > 4ULL * 1024 * 1024 * 1024)
        throw Error(ErrorCode::Invalid, "Managed wheel closure exceeds 4 GiB");
    return wheels;
}
Json normalize_format_inventory(const Json &report) {
    if (!report.value("installed", false) || !report.contains("versions"))
        throw Error(
            ErrorCode::Incompatible,
            "Store has no persisted component manifest; explicit legacy upgrade is required");
    const auto &v = report.at("versions");
    const std::set<std::string> known = {"manifest",          "min_reader", "document_keys",
                                         "document_envelope", "indexes",    "graph_storage",
                                         "graph_wal",         "iam"};
    for (auto &[key, value] : v.items())
        if (!known.contains(key))
            throw Error(ErrorCode::Incompatible, "Unknown persisted storage component: " + key);
    Json out = Json::object();
    for (auto *key : {"manifest", "min_reader", "document_keys", "document_envelope", "indexes",
                      "graph_storage", "graph_wal"}) {
        if (!v.contains(key) || !v.at(key).is_number_unsigned())
            throw Error(ErrorCode::Incompatible, "Incomplete native format inventory");
        out[key] = v.at(key);
    }
    if (v.contains("iam")) {
        if (!v.at("iam").is_number_unsigned())
            throw Error(ErrorCode::Incompatible, "Unknown IAM storage format");
        out["iam"] = v.at("iam");
    }
    // No invented RocksDB WAL/catalog/protocol/vector format versions.
    return out;
}
} // namespace nexora::lifecycle
