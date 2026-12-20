#pragma once
#include "Lifecycle.h"
#include <map>

namespace nexora::lifecycle {
struct MigrationSpec {
    std::string id, version;
    Json from, to;
    std::vector<std::string> dependencies;
    bool metadata_only = false, reversible = false, idempotent_resume = false;
};
struct MigrationContext {
    fs::path database, inventory;
    Journal &journal;
    std::string update_id;
    Json checkpoint;
};
class IMigration {
  public:
    virtual ~IMigration() = default;
    virtual MigrationSpec specification() const = 0;
    virtual void preflight(const MigrationContext &) const = 0;
    virtual Json apply(MigrationContext &) = 0;
};
class MigrationRegistry {
    std::map<std::string, std::shared_ptr<IMigration>> handlers_;

  public:
    void add(std::shared_ptr<IMigration>);
    std::vector<std::shared_ptr<IMigration>> plan(const Json &requested, const Json &current) const;
    Json execute(const Json &requested, Json current, MigrationContext, bool authorized,
                 bool backup_verified, bool recovery_plan_verified) const;
};
} // namespace nexora::lifecycle
