#pragma once
#include "Lifecycle.h"

namespace nexora::lifecycle {
struct ProcessResult {
    int exit_code = -1;
    bool timed_out = false;
    std::string output;
};
class IProcessRunner {
  public:
    virtual ~IProcessRunner() = default;
    virtual ProcessResult run(const fs::path &executable, const std::vector<std::string> &arguments,
                              std::chrono::seconds timeout, size_t output_limit = 1024 * 1024) = 0;
};
std::shared_ptr<IProcessRunner> process_runner();
void require_process(const ProcessResult &, const std::string &operation);
struct InstallationInventory {
    Json data;
    bool managed = false, automatic_install = false;
    std::string provider, version, scope, reason;
    static InstallationInventory parse(const Json &);
};
InstallationInventory inspect_python(IProcessRunner &, const fs::path &interpreter,
                                     const fs::path &trusted_helper = {});
struct ManagedEnvironment {
    fs::path root, python, uv, helper;
    std::string provider;
    bool require_root_owner = true;
    std::chrono::seconds process_timeout{300};
    static ManagedEnvironment read(const fs::path &root, const Json &settings, bool privileged);
};
// Complete signed wheel closure. No executable/requirement options from metadata.
struct Wheel {
    std::string name, version;
    Artifact artifact;
};
std::vector<Wheel> release_wheels(const Manifest &, const Artifact &);
Json normalize_format_inventory(const Json &native_report);
} // namespace nexora::lifecycle
