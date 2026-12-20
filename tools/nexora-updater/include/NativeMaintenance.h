#pragma once
#include "Installation.h"
namespace nexora::updater {
using namespace nexora::lifecycle;
Json offline_inventory(const fs::path &database);
Json create_offline_backup(const fs::path &database, const fs::path &graphs,
                           const fs::path &target);
Json verify_offline_backup(const fs::path &bundle, const fs::path &database, const fs::path &graphs,
                           std::chrono::seconds max_age, bool require_restore = false);
Json restore_offline_backup(const fs::path &bundle, const fs::path &database, const fs::path &graphs,
                            const fs::path &target, std::chrono::seconds max_age);
} // namespace nexora::updater
