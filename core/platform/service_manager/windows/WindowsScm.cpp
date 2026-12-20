#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "ServiceManager.h"
#include <algorithm>
#include <windows.h>

namespace nexora::platform {
namespace {
struct Handle {
    SC_HANDLE ptr = nullptr;
    explicit Handle(SC_HANDLE h) : ptr(h) {}
    ~Handle() {
        if (ptr)
            CloseServiceHandle(ptr);
    }
    Handle(const Handle &) = delete;
};
Error last_error() {
    DWORD e = GetLastError();
    auto code = e == ERROR_ACCESS_DENIED             ? ServiceError::PermissionDenied
                : e == ERROR_SERVICE_DOES_NOT_EXIST  ? ServiceError::NotFound
                : e == ERROR_SERVICE_REQUEST_TIMEOUT ? ServiceError::Timeout
                : e == RPC_S_SERVER_UNAVAILABLE      ? ServiceError::BackendUnavailable
                : e == ERROR_SERVICE_DISABLED || e == ERROR_DEPENDENT_SERVICES_RUNNING
                    ? ServiceError::Rejected
                    : ServiceError::SystemError;
    return {code, "Windows SCM error " + std::to_string(e), static_cast<int>(e)};
}
class Scm final : public IServiceManager {
    std::vector<std::string> allowed_;
    std::chrono::milliseconds timeout_;
    bool permitted(const std::string &s) {
        return valid_service_name(s) &&
               std::find(allowed_.begin(), allowed_.end(), s) != allowed_.end();
    }

  public:
    explicit Scm(std::vector<std::string> a, std::chrono::milliseconds timeout)
        : allowed_(std::move(a)), timeout_(timeout) {}
    Result<bool> available() override {
        Handle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
        if (!scm.ptr)
            return {{}, last_error()};
        return Result<bool>::success(true);
    }
    Result<ServiceInfo> inspect(const std::string &name) override {
        if (!permitted(name))
            return Result<ServiceInfo>::failure(ServiceError::InvalidConfiguration,
                                                "Service is not allowlisted");
        Handle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
        if (!scm.ptr)
            return {{}, last_error()};
        std::wstring wide(name.begin(), name.end());
        Handle service(
            OpenServiceW(scm.ptr, wide.c_str(), SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG));
        ServiceInfo info;
        info.name = name;
        if (!service.ptr) {
            auto e = last_error();
            if (e.code == ServiceError::NotFound) {
                info.state = ServiceState::NotInstalled;
                return Result<ServiceInfo>::success(info);
            }
            return {{}, e};
        }
        SERVICE_STATUS_PROCESS status{};
        DWORD needed = 0;
        if (!QueryServiceStatusEx(service.ptr, SC_STATUS_PROCESS_INFO,
                                  reinterpret_cast<BYTE *>(&status), sizeof(status), &needed))
            return {{}, last_error()};
        info.exists = true;
        switch (status.dwCurrentState) {
        case SERVICE_RUNNING:
            info.state = ServiceState::Running;
            break;
        case SERVICE_START_PENDING:
            info.state = ServiceState::Starting;
            break;
        case SERVICE_STOP_PENDING:
            info.state = ServiceState::Stopping;
            break;
        case SERVICE_STOPPED:
            info.state = status.dwWin32ExitCode ? ServiceState::Failed : ServiceState::Stopped;
            break;
        default:
            info.state = ServiceState::Unknown;
        }
        info.failed = info.state == ServiceState::Failed;
        QueryServiceConfigW(service.ptr, nullptr, 0, &needed);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || needed > 1024 * 1024)
            return {{}, last_error()};
        std::vector<BYTE> buffer(needed);
        auto config = reinterpret_cast<QUERY_SERVICE_CONFIGW *>(buffer.data());
        if (!QueryServiceConfigW(service.ptr, config, needed, &needed))
            return {{}, last_error()};
        auto utf8 = [](const wchar_t *text) {
            int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
            std::string result(n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), n, nullptr, nullptr);
            if (!result.empty())
                result.pop_back();
            return result;
        };
        info.description = utf8(config->lpDisplayName);
        info.executable = utf8(config->lpBinaryPathName);
        info.startup = config->dwStartType == SERVICE_AUTO_START ? StartupType::Automatic
                       : config->dwStartType == SERVICE_DISABLED ? StartupType::Disabled
                                                                 : StartupType::Manual;
        return Result<ServiceInfo>::success(info);
    }
    Result<bool> request(const std::string &name, ServiceOperation operation) override {
        if (!permitted(name))
            return Result<bool>::failure(ServiceError::InvalidConfiguration,
                                         "Service is not allowlisted");
        if (operation == ServiceOperation::Restart) {
            if (timeout_.count() <= 0)
                return Result<bool>::failure(ServiceError::InvalidConfiguration,
                                             "Positive restart timeout required");
            auto stopped = request(name, ServiceOperation::Stop);
            if (!stopped)
                return stopped;
            auto state = wait_for(name, ServiceState::Stopped, timeout_);
            if (!state)
                return {{}, state.error};
            return request(name, ServiceOperation::Start);
        }
        Handle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
        if (!scm.ptr)
            return {{}, last_error()};
        DWORD rights = operation == ServiceOperation::Start  ? SERVICE_START
                       : operation == ServiceOperation::Stop ? SERVICE_STOP
                                                             : SERVICE_CHANGE_CONFIG;
        std::wstring wide(name.begin(), name.end());
        Handle service(OpenServiceW(scm.ptr, wide.c_str(), rights));
        if (!service.ptr)
            return {{}, last_error()};
        SERVICE_STATUS status{};
        BOOL ok =
            operation == ServiceOperation::Start ? StartServiceW(service.ptr, 0, nullptr)
            : operation == ServiceOperation::Stop
                ? ControlService(service.ptr, SERVICE_CONTROL_STOP, &status)
                : ChangeServiceConfigW(service.ptr, SERVICE_NO_CHANGE,
                                       operation == ServiceOperation::Enable ? SERVICE_AUTO_START
                                                                             : SERVICE_DISABLED,
                                       SERVICE_NO_CHANGE, nullptr, nullptr, nullptr, nullptr,
                                       nullptr, nullptr, nullptr);
        if (!ok) {
            auto code = GetLastError();
            if ((operation == ServiceOperation::Start && code == ERROR_SERVICE_ALREADY_RUNNING) ||
                (operation == ServiceOperation::Stop && code == ERROR_SERVICE_NOT_ACTIVE))
                return Result<bool>::success(true);
            return {{}, last_error()};
        }
        return Result<bool>::success(true);
    }
};
} // namespace
std::shared_ptr<IServiceManager> make_service_manager(std::vector<std::string> allowed,
                                                      std::chrono::milliseconds timeout) {
    return std::make_shared<Scm>(std::move(allowed), timeout);
}
} // namespace nexora::platform
