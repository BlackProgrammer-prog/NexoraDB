#include "ServiceManager.h"
#include <algorithm>
#include <thread>

namespace nexora::platform {
bool valid_service_name(const std::string &name) {
    return !name.empty() && name.size() <= 128 && name.front() != '-' &&
           std::all_of(name.begin(), name.end(), [](unsigned char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '.' || c == '_' || c == '-';
           });
}
std::string state_name(ServiceState s) {
    switch (s) {
    case ServiceState::NotInstalled:
        return "not_installed";
    case ServiceState::Stopped:
        return "stopped";
    case ServiceState::Starting:
        return "starting";
    case ServiceState::Running:
        return "running";
    case ServiceState::Stopping:
        return "stopping";
    case ServiceState::Failed:
        return "failed";
    default:
        return "unknown";
    }
}
Result<ServiceInfo> IServiceManager::wait_for(const std::string &name, ServiceState state,
                                              std::chrono::milliseconds timeout) {
    if (timeout.count() <= 0)
        return Result<ServiceInfo>::failure(ServiceError::InvalidConfiguration, "Invalid timeout");
    const auto end = std::chrono::steady_clock::now() + timeout;
    do {
        auto info = inspect(name);
        if (!info)
            return info;
        if (info.value->state == state)
            return info;
        if (info.value->state == ServiceState::Failed && state != ServiceState::Failed)
            return Result<ServiceInfo>::failure(ServiceError::Rejected,
                                                "Service entered failed state");
        if (!info.value->exists && state != ServiceState::NotInstalled)
            return Result<ServiceInfo>::failure(ServiceError::NotFound, "Service not installed");
        auto left = end - std::chrono::steady_clock::now();
        if (left <= decltype(left)::zero())
            break;
        std::this_thread::sleep_for(
            std::min(std::chrono::duration_cast<std::chrono::milliseconds>(left),
                     std::chrono::milliseconds(50)));
    } while (std::chrono::steady_clock::now() < end);
    return Result<ServiceInfo>::failure(ServiceError::Timeout,
                                        "Service state transition timed out");
}
std::future<Result<ServiceInfo>> transition_async(std::shared_ptr<IServiceManager> manager,
                                                  std::string name, ServiceOperation operation,
                                                  ServiceState state,
                                                  std::chrono::milliseconds timeout) {
    return std::async(std::launch::async, [=] {
        auto requested = manager->request(name, operation);
        if (!requested)
            return Result<ServiceInfo>{{}, requested.error};
        return manager->wait_for(name, state, timeout);
    });
}
} // namespace nexora::platform
