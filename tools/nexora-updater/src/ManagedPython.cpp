#include "Supervisor.h"
#include <fstream>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace nexora::updater {
namespace {
void sync_dir(const fs::path &path) {
#ifdef _WIN32
    throw Error(ErrorCode::Unsupported, "Windows managed installation is unsupported");
#else
    int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        throw Error(ErrorCode::Io, "Cannot open version directory");
    int rc = fsync(fd);
    close(fd);
    if (rc != 0)
        throw Error(ErrorCode::Io, "Cannot sync version directory");
#endif
}
void sync_tree(const fs::path &root) {
#ifndef _WIN32
    // Venv stdlib links are allowed; all regular files have their content synced.
    std::vector<fs::path> directories{root};
    for (auto &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_symlink())
            continue;
        if (entry.is_directory()) {
            directories.push_back(entry.path());
            continue;
        }
        if (!entry.is_regular_file())
            throw Error(ErrorCode::Permission, "Special file in prepared environment");
        int fd = open(entry.path().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            throw Error(ErrorCode::Io, "Cannot sync prepared environment file");
        int rc = fsync(fd);
        close(fd);
        if (rc != 0)
            throw Error(ErrorCode::Io, "Prepared environment fsync failed");
    }
    for (auto i = directories.rbegin(); i != directories.rend(); ++i)
        sync_dir(*i);
#else
    (void)root;
    throw Error(ErrorCode::Unsupported, "Windows managed durability unsupported");
#endif
}
class Managed final : public IInstallationProvider {
    ManagedEnvironment config_;
    std::shared_ptr<IProcessRunner> runner_;
    std::function<void(const std::string &)> progress_;
    void step(const std::string &name) {
        if (progress_)
            progress_(name);
    }
    void run(const fs::path &exe, std::vector<std::string> args, const std::string &operation) {
        require_process(runner_->run(exe, args, config_.process_timeout), operation);
    }

  public:
    Managed(ManagedEnvironment c, std::shared_ptr<IProcessRunner> r)
        : config_(std::move(c)), runner_(std::move(r)) {}
    std::string name() const override { return config_.provider; }
    Json active_identity() const override {
        auto target = fs::canonical(config_.root / "current");
        auto versions = fs::canonical(config_.root / "versions");
        auto relative = target.lexically_relative(versions);
        if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
            throw Error(ErrorCode::Permission, "Active environment escapes versioned root");
        Json files = Json::object(), links = Json::object();
        for (auto &entry : fs::recursive_directory_iterator(target)) {
            auto name = entry.path().lexically_relative(target).string();
            if (entry.is_symlink())
                links[name] = fs::read_symlink(entry.path()).string();
            else if (entry.is_regular_file())
                files[name] = sha256(entry.path());
            else if (!entry.is_directory())
                throw Error(ErrorCode::Permission, "Special file in active environment");
        }
        return {{"link", fs::read_symlink(config_.root / "current").string()},
                {"files", files},
                {"links", links}};
    }
    void set_progress(std::function<void(const std::string &)> p) override {
        progress_ = std::move(p);
    }
    bool service_matches(const platform::ServiceInfo &info) const override {
        return fs::path(info.executable) == config_.root / "current/bin/nexoradb";
    }
    Json prepare(const Manifest &m, const Artifact &artifact, const fs::path &staged) override {
#ifdef _WIN32
        throw Error(ErrorCode::Unsupported, "Managed Python installation is Linux-only");
#else
        auto inventory =
            inspect_python(*runner_, config_.root / "current/venv/bin/python", config_.helper);
        if (!inventory.managed || inventory.provider != config_.provider ||
            inventory.scope != config_.root.string() ||
            inventory.data.at("base_python") != config_.python.string())
            throw Error(ErrorCode::Permission,
                        "Active environment is not a delegated NexoraDB server environment");
        auto version = runner_->run(
            config_.python,
            {"-I", "-B", "-c",
             "import sys; print(str(sys.version_info[0])+'.'+str(sys.version_info[1]))"},
            std::chrono::seconds(10));
        require_process(version, "Python runtime verification");
        auto actual = version.output;
        while (!actual.empty() && std::isspace(static_cast<unsigned char>(actual.back())))
            actual.pop_back();
        if (std::find(m.data.at("python_versions").begin(), m.data.at("python_versions").end(),
                      actual) == m.data.at("python_versions").end())
            throw Error(ErrorCode::Incompatible,
                        "Configured interpreter is not supported by this release");
        auto wheels = release_wheels(m, artifact);
        auto previous = fs::read_symlink(config_.root / "current");
        if (previous.is_absolute() || previous.lexically_normal() != previous ||
            *previous.begin() != "versions")
            throw Error(ErrorCode::Permission, "Invalid managed activation link");
        for (auto &part : previous)
            if (part == "..")
                throw Error(ErrorCode::Permission, "Escaping managed activation link");
        auto versions = config_.root / "versions";
        require_trusted_path(versions, config_.require_root_owner, true);
        fs::path relative =
            fs::path("versions") / (m.version.str() + "-" + artifact.digest.substr(0, 16) + "-" +
                                    sha256_bytes(staged.string()).substr(0, 8));
        auto destination = config_.root / relative;
        if (!fs::create_directory(destination))
            throw Error(ErrorCode::Conflict,
                        "Prepared target already exists; inspect interrupted update");
        fs::permissions(destination, fs::perms::owner_all);
        auto wheelhouse = destination / "wheelhouse";
        fs::create_directory(wheelhouse);
        std::string dependencies, application;
        for (size_t index = 0; index < wheels.size(); ++index) {
            const auto &wheel = wheels[index];
            auto source = index == 0
                              ? staged
                              : fs::path(staged.string() + ".wheels") / wheel.artifact.filename;
            require_trusted_path(source, false);
            if (fs::file_size(source) != wheel.artifact.size ||
                sha256(source) != wheel.artifact.digest)
                throw Error(ErrorCode::Untrusted,
                            "Authenticated wheel changed: " + wheel.artifact.filename);
            auto copy = wheelhouse / wheel.artifact.filename;
            fs::copy_file(source, copy, fs::copy_options::none);
            if (sha256(copy) != wheel.artifact.digest)
                throw Error(ErrorCode::Untrusted, "Prepared wheel hash mismatch");
            auto line = wheel.name + "==" + wheel.version +
                        " --hash=sha256:" + wheel.artifact.digest + "\n";
            (index == 0 ? application : dependencies) += line;
        }
        atomic_write(destination / "dependencies.lock", dependencies);
        atomic_write(destination / "application.lock", application);
        auto venv = destination / "venv";
        step("environment_creation_intent");
        if (config_.provider == "pip")
            run(config_.python, {"-I", "-B", "-m", "venv", "--copies", venv.string()},
                "Create managed Python environment");
        else
            run(config_.uv,
                {"venv", "--python", config_.python.string(), "--no-python-downloads", "--no-cache",
                 venv.string()},
                "Create uv environment");
        step("environment_created");
        auto python = venv / "bin/python";
        auto install = [&](const fs::path &lock) {
            std::vector<std::string> args;
            fs::path exe;
            if (config_.provider == "pip") {
                exe = python;
                args = {"-I",         "-B",
                        "-m",         "pip",
                        "--isolated", "--disable-pip-version-check",
                        "install",    "--no-cache-dir"};
            } else {
                exe = config_.uv;
                args = {"pip", "install", "--python", python.string(), "--no-config", "--no-cache"};
            }
            for (auto &arg : std::vector<std::string>{"--no-index", "--no-deps", "--require-hashes",
                                                      "--only-binary", ":all:", "--find-links",
                                                      wheelhouse.string(), "-r", lock.string()})
                args.push_back(arg);
            run(exe, args, "Install authenticated locked wheels");
        };
        step("dependency_installation_intent");
        if (!dependencies.empty())
            install(destination / "dependencies.lock");
        step("dependencies_installed");
        step("wheel_installation_intent");
        install(destination / "application.lock");
        step("wheel_installed");
        if (config_.provider == "pip")
            run(python, {"-I", "-B", "-m", "pip", "--isolated", "check"},
                "Dependency closure validation");
        else
            run(config_.uv,
                {"pip", "check", "--python", python.string(), "--no-config", "--no-cache"},
                "Dependency closure validation");
        auto probe_args =
            config_.helper.empty()
                ? std::vector<std::string>{"-I",           "-B",
                                           "-m",           "nexoradb.maintenance",
                                           "probe",        "--expected-version",
                                           m.version.str()}
                : std::vector<std::string>{
                      "-I",           "-B", config_.helper.string(), "probe", "--expected-version",
                      m.version.str()};
        auto probe = runner_->run(python, probe_args, config_.process_timeout);
        require_process(probe, "Native extension and isolated storage probe");
        auto proof = Json::parse(probe.output);
        if (proof.at("version") != m.version.str() ||
            proof.at("native_version") != m.version.str() ||
            !proof.at("native_import").get<bool>() ||
            !proof.at("isolated_storage_probe").get<bool>())
            throw Error(ErrorCode::Incompatible, "Native runtime verification is incomplete");
        step("native_verified");
        fs::create_directory(destination / "bin");
        // Fixed Python launcher; no shell, no relocation of venv shebangs.
        auto launcher =
            "#!" + python.string() + " -B\nfrom nexoradb.commands import main\nmain()\n";
        atomic_write(destination / "bin/nexoradb", launcher);
        fs::permissions(destination / "bin/nexoradb",
                        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                            fs::perms::others_read | fs::perms::others_exec);
        atomic_write(destination / "release.json", m.data.dump());
        atomic_write(destination / "probe.json", proof.dump());
        // Server account must traverse/read the completed version; no write permission.
        for (auto &entry : fs::recursive_directory_iterator(destination)) {
            if (entry.is_symlink())
                continue;
            fs::permissions(entry.path(), fs::perms::group_read | fs::perms::others_read,
                            fs::perm_options::add);
            if (entry.is_directory())
                fs::permissions(entry.path(), fs::perms::group_exec | fs::perms::others_exec,
                                fs::perm_options::add);
        }
        fs::permissions(destination,
                        fs::perms::group_read | fs::perms::group_exec | fs::perms::others_read |
                            fs::perms::others_exec,
                        fs::perm_options::add);
        sync_tree(destination);
        sync_dir(versions);
        Json files = Json::object(), links = Json::object();
        for (auto &entry : fs::recursive_directory_iterator(destination)) {
            auto name = entry.path().lexically_relative(destination).string();
            if (entry.is_symlink())
                links[name] = fs::read_symlink(entry.path()).string();
            else if (entry.is_regular_file())
                files[name] = sha256(entry.path());
        }
        return {{"previous", previous.string()},
                {"target", relative.string()},
                {"digest", artifact.digest},
                {"files", files},
                {"links", links},
                {"probe", proof}};
#endif
    }
    void activate(const Json &prepared) override {
        auto next = config_.root / ".current.next";
        if (fs::exists(fs::symlink_status(next)))
            throw Error(ErrorCode::Conflict, "Interrupted activation requires inspection");
        fs::create_symlink(prepared.at("target").get<std::string>(), next);
        sync_dir(config_.root);
        fs::rename(next, config_.root / "current");
        sync_dir(config_.root);
    }
    bool verify(const Json &prepared) override {
        if (fs::read_symlink(config_.root / "current") !=
            fs::path(prepared.at("target").get<std::string>()))
            return false;
        auto target = config_.root / prepared.at("target").get<std::string>();
        auto identity = active_identity();
        return identity.at("files") == prepared.at("files") &&
               identity.at("links") == prepared.at("links");
    }
    bool verify_prepared(const Json &prepared) const override {
        auto target = config_.root / prepared.at("target").get<std::string>();
        Json files = Json::object(), links = Json::object();
        for (const auto &entry : fs::recursive_directory_iterator(target)) {
            auto name = entry.path().lexically_relative(target).string();
            if (entry.is_symlink())
                links[name] = fs::read_symlink(entry.path()).string();
            else if (entry.is_regular_file())
                files[name] = sha256(entry.path());
            else if (!entry.is_directory())
                return false;
        }
        return files == prepared.at("files") && links == prepared.at("links");
    }
};
} // namespace
std::unique_ptr<IInstallationProvider> managed_python_provider(ManagedEnvironment c,
                                                               std::shared_ptr<IProcessRunner> r) {
    return std::make_unique<Managed>(std::move(c), std::move(r));
}
} // namespace nexora::updater
