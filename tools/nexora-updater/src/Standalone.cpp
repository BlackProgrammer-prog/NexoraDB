#include "Supervisor.h"
#include <fstream>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace nexora::updater {
namespace {
void sync_directory(const fs::path &p) {
#ifdef _WIN32
    (void)p;
    throw Error(ErrorCode::Unsupported, "Windows durable activation is not implemented");
#else
    int fd = open(p.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        throw Error(ErrorCode::Io, "Cannot open installation directory");
    int rc = fsync(fd);
    close(fd);
    if (rc != 0)
        throw Error(ErrorCode::Io, "Installation directory fsync failed");
#endif
}
class Standalone final : public IInstallationProvider {
    fs::path root_;

  public:
    explicit Standalone(fs::path root) : root_(std::move(root)) {}
    std::string name() const override { return "standalone"; }
    bool service_matches(const platform::ServiceInfo &info) const override {
        return fs::path(info.executable) == root_ / "current/bin/nexoradb";
    }
    Json active_identity() const override {
        return {{"link", fs::read_symlink(root_ / "current").string()},
                {"executable_digest", sha256(root_ / "current/bin/nexoradb")}};
    }
    Json prepare(const Manifest &m, const Artifact &a, const fs::path &artifact) override {
#ifdef _WIN32
        (void)m;
        (void)a;
        (void)artifact;
        throw Error(ErrorCode::Unsupported, "Windows installation not supported");
#else
        const bool privileged = geteuid() == 0;
        require_trusted_path(root_, privileged, true);
        auto current = root_ / "current";
        if (!fs::is_symlink(fs::symlink_status(current)))
            throw Error(ErrorCode::Invalid,
                        "Standalone current must be an explicitly provisioned symlink");
        auto previous = fs::read_symlink(current);
        if (previous.is_absolute() || previous.lexically_normal() != previous ||
            previous.begin() == previous.end() || *previous.begin() != "versions")
            throw Error(ErrorCode::Permission, "Previous installation is outside versioned layout");
        for (const auto &c : previous)
            if (c == "..")
                throw Error(ErrorCode::Permission, "Unsafe previous installation");
        require_trusted_path(root_ / previous, privileged, true);
        require_trusted_path(root_ / previous / "bin/nexoradb", privileged);
        auto versions = root_ / "versions";
        require_trusted_path(versions, privileged, true);
        const auto relative =
            fs::path("versions") / (m.version.str() + "-" + a.digest.substr(0, 16) + "-" +
                                    sha256_bytes(artifact.string()).substr(0, 8));
        auto destination = root_ / relative;
        if (fs::exists(destination))
            throw Error(
                ErrorCode::Conflict,
                "Target installation directory already exists; inspect interrupted preparation");
        fs::create_directory(destination);
        fs::permissions(destination, fs::perms::owner_all);
        fs::create_directory(destination / "bin");
        auto executable = destination / "bin/nexoradb";
        // Only a complete, signed, self-contained Linux executable is accepted.
        std::ifstream in(artifact, std::ios::binary);
        char magic[5]{};
        in.read(magic, 5);
        if (in.gcount() != 5 ||
            std::string(magic, 4) != std::string("\x7f"
                                                 "ELF",
                                                 4) ||
            magic[4] != 2)
            throw Error(
                ErrorCode::Unsupported,
                "Standalone provider requires a signed ELF64 server, not a wheel or archive");
        fs::copy_file(artifact, executable, fs::copy_options::none);
        fs::permissions(executable, fs::perms::owner_all | fs::perms::group_read |
                                        fs::perms::group_exec | fs::perms::others_read |
                                        fs::perms::others_exec);
        // Do not mutate the active executable. Sync the inactive version first.
        int fd = open(executable.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            throw Error(ErrorCode::Io, "Cannot open prepared executable");
        int rc = fsync(fd);
        close(fd);
        if (rc != 0 || sha256(executable) != a.digest)
            throw Error(ErrorCode::Untrusted, "Prepared executable verification failed");
        atomic_write(destination / "release.json", m.data.dump());
        fs::permissions(destination / "release.json",
                        fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                            fs::perms::others_read);
        fs::permissions(destination / "bin", fs::perms::owner_all | fs::perms::group_read |
                                                 fs::perms::group_exec | fs::perms::others_read |
                                                 fs::perms::others_exec);
        fs::permissions(destination, fs::perms::owner_all | fs::perms::group_read |
                                         fs::perms::group_exec | fs::perms::others_read |
                                         fs::perms::others_exec);
        sync_directory(destination / "bin");
        sync_directory(destination);
        sync_directory(versions);
        return {
            {"previous", previous.string()}, {"target", relative.string()}, {"digest", a.digest}};
#endif
    }
    void activate(const Json &prepared) override {
        auto next = root_ / ".current.next";
        if (fs::exists(fs::symlink_status(next)))
            throw Error(ErrorCode::Conflict, "Interrupted activation link exists");
        fs::create_symlink(prepared.at("target").get<std::string>(), next);
        sync_directory(root_);
        fs::rename(next, root_ / "current");
        sync_directory(root_);
    }
    bool verify(const Json &prepared) override {
        return fs::read_symlink(root_ / "current") ==
                   fs::path(prepared.at("target").get<std::string>()) &&
               sha256(root_ / prepared.at("target").get<std::string>() / "bin/nexoradb") ==
                   prepared.at("digest");
    }
    bool verify_prepared(const Json &prepared) const override {
        return sha256(root_ / prepared.at("target").get<std::string>() / "bin/nexoradb") ==
               prepared.at("digest");
    }
};
} // namespace
std::unique_ptr<IInstallationProvider> standalone_provider(fs::path root) {
    return std::make_unique<Standalone>(std::move(root));
}
std::unique_ptr<IInstallationProvider> installation_provider(const std::string &name,
                                                             fs::path root) {
    if (name == "standalone")
        return standalone_provider(std::move(root));
    throw Error(ErrorCode::Unsupported,
                "Provider " + name +
                    " requires packaging integration; pip/uv/system/container environments are "
                    "never modified by the standalone provider");
}
} // namespace nexora::updater
