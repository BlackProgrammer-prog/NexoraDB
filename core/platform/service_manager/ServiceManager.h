#pragma once
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace nexora::platform {
enum class ServiceState { Unknown, NotInstalled, Stopped, Starting, Running, Stopping, Failed };
enum class ServiceError {
    NotFound,
    PermissionDenied,
    Timeout,
    BackendUnavailable,
    Rejected,
    InvalidConfiguration,
    SystemError,
    Unsupported
};
enum class ServiceOperation { Start, Stop, Restart, Enable, Disable };
enum class StartupType { Unknown, Automatic, Manual, Disabled, Static };
struct Error {
    ServiceError code;
    std::string message;
    int native_code = 0;
};
template <class T> struct Result {
    std::optional<T> value;
    std::optional<Error> error;
    explicit operator bool() const { return value.has_value() && !error; }
    static Result success(T v) { return {std::move(v), {}}; }
    static Result failure(ServiceError code, std::string message, int native = 0) {
        return {{}, Error{code, std::move(message), native}};
    }
};
struct ServiceInfo {
    std::string name, description, executable;
    ServiceState state = ServiceState::Unknown;
    StartupType startup = StartupType::Unknown;
    bool failed = false;
    bool exists = false;
};
class IServiceManager {
  public:
    virtual ~IServiceManager() = default;
    virtual Result<bool> available() = 0;
    virtual Result<ServiceInfo> inspect(const std::string &service) = 0;
    // Requests a transition. Call wait_for to observe completion.
    virtual Result<bool> request(const std::string &service, ServiceOperation operation) = 0;
    Result<ServiceInfo> wait_for(const std::string &, ServiceState, std::chrono::milliseconds);
};
// Caller schedules this work on a management worker, never a query worker.
std::future<Result<ServiceInfo>> transition_async(std::shared_ptr<IServiceManager>, std::string,
                                                  ServiceOperation, ServiceState,
                                                  std::chrono::milliseconds);
bool valid_service_name(const std::string &);
std::string state_name(ServiceState);
// Only names in trusted configuration are controllable. No registration API.
std::shared_ptr<IServiceManager>
make_service_manager(std::vector<std::string> allowed,
                     std::chrono::milliseconds call_timeout = std::chrono::seconds(10));
} // namespace nexora::platform
