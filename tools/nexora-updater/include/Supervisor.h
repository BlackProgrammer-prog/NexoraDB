#pragma once
#include "Installation.h"
#include "Lifecycle.h"
#include "Migration.h"
#include "ServiceManager.h"

namespace nexora::updater {
using namespace nexora::lifecycle;
struct MaintenanceReport {
    bool healthy = false, permitted = false, migration_active = true, backup_verified = false,
         storage_compatible = false;
    std::string reason;
};
class IMaintenanceCoordinator {
  public:
    virtual ~IMaintenanceCoordinator() = default;
    virtual MaintenanceReport preflight(const Manifest &, const Environment &) = 0;
    virtual void request_graceful_shutdown() = 0;
    virtual bool post_update_health() = 0;
    virtual void recovery_required(const std::string &) = 0;
    virtual void set_target(const Manifest &) {}
    virtual bool backup_planned() const { return false; }
    virtual bool supports_structured_recovery() const { return false; }
    virtual Json after_shutdown(const Manifest &m, const Environment &e, const std::string &) {
        if (m.data.at("backup_required").get<bool>() && !e.backup_verified)
            throw Error(ErrorCode::RecoveryRequired,
                        "Verified recovery point required before activation");
        return Json::object();
    }
};
class IInstallationProvider {
  public:
    virtual ~IInstallationProvider() = default;
    virtual std::string name() const = 0;
    virtual Json prepare(const Manifest &, const Artifact &, const fs::path &artifact) = 0;
    virtual void activate(const Json &prepared) = 0;
    virtual bool verify(const Json &prepared) = 0;
    virtual bool verify_prepared(const Json &) const {
        throw Error(ErrorCode::Unsupported,
                    "Provider has no inactive-runtime verification contract");
    }
    virtual bool service_matches(const platform::ServiceInfo &) const { return false; }
    virtual void set_progress(std::function<void(const std::string &)>) {}
    virtual Json active_identity() const { return Json::object(); }
    // No generic rollback operation: data compatibility must be established first.
};
std::unique_ptr<IInstallationProvider> standalone_provider(fs::path installation_root);
std::unique_ptr<IInstallationProvider> installation_provider(const std::string &, fs::path root);
std::unique_ptr<IInstallationProvider>
managed_python_provider(ManagedEnvironment,
                        std::shared_ptr<IProcessRunner> runner = process_runner());
struct Configuration {
    fs::path state_directory, staging_directory, installation_root, maintenance_file;
    std::string service = "nexoradb.service";
    Trust trust;
    Environment environment;
    Policy policy;
    Json settings;
    Json installation_inventory = Json::object();
    std::optional<ManagedEnvironment> managed;
    std::chrono::milliseconds service_timeout{60000};
    static Configuration read(const fs::path &, bool privileged);
};
std::unique_ptr<IMaintenanceCoordinator>
maintenance_adapter(const Configuration &, std::shared_ptr<platform::IServiceManager>);
Json host_health(const Configuration &,
                 const std::optional<std::string> &expected_version = std::nullopt,
                 const Json &expected_formats = Json::object());
class Supervisor {
    Journal &journal_;
    Trust trust_;
    Environment environment_;
    platform::IServiceManager &services_;
    std::string service_;
    IInstallationProvider &installer_;
    IMaintenanceCoordinator &maintenance_;
    std::chrono::milliseconds timeout_;
    std::function<void(const std::string &)> failure_hook_;
    const MigrationRegistry *migrations_ = nullptr;
    fs::path database_, inventory_;
    bool recovery_plan_verified_ = false;
    void checkpoint(const std::string &, const std::string &, const Json &details = Json::object());

  public:
    Supervisor(Journal &, Trust, Environment, platform::IServiceManager &, std::string,
               IInstallationProvider &, IMaintenanceCoordinator &, std::chrono::milliseconds,
               std::function<void(const std::string &)> failure_hook = {});
    void apply(const std::string &id, const Approval &);
    // On restart, ambiguous installation states require explicit operator recovery.
    void reconcile_interrupted();
    void configure_migrations(const MigrationRegistry &r, fs::path database, fs::path inventory,
                              bool recovery_plan_verified = false) {
        migrations_ = &r;
        database_ = std::move(database);
        inventory_ = std::move(inventory);
        recovery_plan_verified_ = recovery_plan_verified;
    }
    void recover_verified(const std::string &id);
};
} // namespace nexora::updater
