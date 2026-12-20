#include "ServiceManager.h"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <systemd/sd-bus.h>

namespace nexora::platform {
namespace {
struct Bus {
    sd_bus *ptr = nullptr;
    ~Bus() { sd_bus_unref(ptr); }
};
struct Message {
    sd_bus_message *ptr = nullptr;
    ~Message() { sd_bus_message_unref(ptr); }
};
struct BusError {
    sd_bus_error e = SD_BUS_ERROR_NULL;
    ~BusError() { sd_bus_error_free(&e); }
};
Error classify(int rc, const sd_bus_error &e) {
    std::string name = e.name ? e.name : "";
    auto code = ServiceError::SystemError;
    if (rc == -EACCES || rc == -EPERM || name.find("AccessDenied") != std::string::npos ||
        name.find("InteractiveAuthorizationRequired") != std::string::npos)
        code = ServiceError::PermissionDenied;
    else if (rc == -ETIMEDOUT || name.find("Timeout") != std::string::npos)
        code = ServiceError::Timeout;
    else if (name.find("NoSuchUnit") != std::string::npos ||
             name.find("NoSuchService") != std::string::npos)
        code = ServiceError::NotFound;
    else if (rc == -ENOENT || rc == -ECONNREFUSED || rc == -ENOTCONN)
        code = ServiceError::BackendUnavailable;
    else if (name.find("Invalid") != std::string::npos)
        code = ServiceError::InvalidConfiguration;
    else if (name.find("Job") != std::string::npos || name.find("UnitMasked") != std::string::npos)
        code = ServiceError::Rejected;
    return {code, e.message ? e.message : "systemd D-Bus operation failed", -rc};
}
constexpr const char *destination = "org.freedesktop.systemd1";
constexpr const char *object = "/org/freedesktop/systemd1";
constexpr const char *manager = "org.freedesktop.systemd1.Manager";
class Systemd final : public IServiceManager {
    std::vector<std::string> allowed_;
    std::chrono::milliseconds timeout_;
    bool permitted(const std::string &name) const {
        return valid_service_name(name) && name.ends_with(".service") &&
               std::find(allowed_.begin(), allowed_.end(), name) != allowed_.end();
    }
    int connect(Bus &bus) const {
        if (!std::filesystem::exists("/run/systemd/system"))
            return -ENOTCONN;
        int rc = sd_bus_open_system(&bus.ptr);
        if (rc < 0)
            return rc;
        return sd_bus_set_method_call_timeout(bus.ptr,
                                              static_cast<uint64_t>(timeout_.count()) * 1000);
    }
    std::string property(Bus &bus, const std::string &path, const char *property, Error &failure) {
        char *value = nullptr;
        BusError error;
        int rc =
            sd_bus_get_property_string(bus.ptr, destination, path.c_str(),
                                       "org.freedesktop.systemd1.Unit", property, &error.e, &value);
        if (rc < 0) {
            failure = classify(rc, error.e);
            return {};
        }
        std::string result(value);
        free(value);
        return result;
    }

  public:
    Systemd(std::vector<std::string> allowed, std::chrono::milliseconds timeout)
        : allowed_(std::move(allowed)), timeout_(timeout) {}
    Result<bool> available() override {
        Bus bus;
        int rc = connect(bus);
        if (rc < 0)
            return {{}, classify(rc, SD_BUS_ERROR_NULL)};
        Message reply;
        BusError error;
        rc = sd_bus_call_method(bus.ptr, destination, object, "org.freedesktop.DBus.Peer", "Ping",
                                &error.e, &reply.ptr, "");
        if (rc < 0)
            return {{}, classify(rc, error.e)};
        return Result<bool>::success(true);
    }
    Result<ServiceInfo> inspect(const std::string &name) override {
        if (!permitted(name))
            return Result<ServiceInfo>::failure(ServiceError::InvalidConfiguration,
                                                "Service is not allowlisted");
        Bus bus;
        int rc = connect(bus);
        if (rc < 0)
            return {{}, classify(rc, SD_BUS_ERROR_NULL)};
        Message reply;
        BusError error;
        rc = sd_bus_call_method(bus.ptr, destination, object, manager, "LoadUnit", &error.e,
                                &reply.ptr, "s", name.c_str());
        ServiceInfo info;
        info.name = name;
        if (rc < 0) {
            auto failure = classify(rc, error.e);
            if (failure.code == ServiceError::NotFound) {
                info.state = ServiceState::NotInstalled;
                return Result<ServiceInfo>::success(info);
            }
            return {{}, failure};
        }
        const char *path = nullptr;
        if (sd_bus_message_read(reply.ptr, "o", &path) < 0)
            return Result<ServiceInfo>::failure(ServiceError::SystemError, "Invalid systemd reply");
        Error failure{ServiceError::SystemError, ""};
        auto load = property(bus, path, "LoadState", failure);
        if (!failure.message.empty())
            return {{}, failure};
        if (load == "not-found") {
            info.state = ServiceState::NotInstalled;
            return Result<ServiceInfo>::success(info);
        }
        info.exists = true;
        auto state = property(bus, path, "ActiveState", failure);
        info.description = property(bus, path, "Description", failure);
        auto startup = property(bus, path, "UnitFileState", failure);
        if (!failure.message.empty())
            return {{}, failure};
        info.state = state == "active"         ? ServiceState::Running
                     : state == "activating"   ? ServiceState::Starting
                     : state == "deactivating" ? ServiceState::Stopping
                     : state == "failed"       ? ServiceState::Failed
                     : state == "inactive"     ? ServiceState::Stopped
                                               : ServiceState::Unknown;
        info.failed = info.state == ServiceState::Failed;
        Message executable;
        BusError executable_error;
        rc = sd_bus_get_property(bus.ptr, destination, path, "org.freedesktop.systemd1.Service",
                                 "ExecStart", &executable_error.e, &executable.ptr,
                                 "a(sasbttttuii)");
        if (rc < 0)
            return {{}, classify(rc, executable_error.e)};
        if (sd_bus_message_enter_container(executable.ptr, 'a', "(sasbttttuii)") > 0 &&
            sd_bus_message_enter_container(executable.ptr, 'r', "sasbttttuii") > 0) {
            const char *binary = nullptr;
            if (sd_bus_message_read(executable.ptr, "s", &binary) > 0)
                info.executable = binary;
        }
        info.startup = startup == "enabled" || startup == "enabled-runtime" ? StartupType::Automatic
                       : startup == "masked" || startup == "masked-runtime" ? StartupType::Disabled
                       : startup == "static"                                ? StartupType::Static
                       : startup == "disabled"                              ? StartupType::Manual
                                                                            : StartupType::Unknown;
        return Result<ServiceInfo>::success(info);
    }
    Result<bool> request(const std::string &name, ServiceOperation op) override {
        if (!permitted(name))
            return Result<bool>::failure(ServiceError::InvalidConfiguration,
                                         "Service is not allowlisted");
        Bus bus;
        int rc = connect(bus);
        if (rc < 0)
            return {{}, classify(rc, SD_BUS_ERROR_NULL)};
        BusError error;
        Message reply;
        if (op == ServiceOperation::Enable || op == ServiceOperation::Disable) {
            Message call;
            rc = sd_bus_message_new_method_call(
                bus.ptr, &call.ptr, destination, object, manager,
                op == ServiceOperation::Enable ? "EnableUnitFiles" : "DisableUnitFiles");
            if (rc >= 0)
                rc = sd_bus_message_open_container(call.ptr, 'a', "s");
            if (rc >= 0)
                rc = sd_bus_message_append(call.ptr, "s", name.c_str());
            if (rc >= 0)
                rc = sd_bus_message_close_container(call.ptr);
            if (rc >= 0)
                rc = sd_bus_message_append(call.ptr, "b", 0); // persistent
            if (rc >= 0 && op == ServiceOperation::Enable)
                rc = sd_bus_message_append(call.ptr, "b", 0); // no force
            if (rc >= 0)
                rc = sd_bus_call(bus.ptr, call.ptr, 0, &error.e, &reply.ptr);
        } else {
            const char *method = op == ServiceOperation::Start  ? "StartUnit"
                                 : op == ServiceOperation::Stop ? "StopUnit"
                                                                : "RestartUnit";
            rc = sd_bus_call_method(bus.ptr, destination, object, manager, method, &error.e,
                                    &reply.ptr, "ss", name.c_str(), "fail");
        }
        if (rc < 0)
            return {{}, classify(rc, error.e)};
        return Result<bool>::success(true);
    }
};
} // namespace
std::shared_ptr<IServiceManager> make_service_manager(std::vector<std::string> allowed,
                                                      std::chrono::milliseconds timeout) {
    if (timeout.count() <= 0 || timeout > std::chrono::minutes(5))
        throw std::invalid_argument("Invalid service call timeout");
    return std::make_shared<Systemd>(std::move(allowed), timeout);
}
} // namespace nexora::platform
