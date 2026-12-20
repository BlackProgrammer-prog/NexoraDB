#include "ServiceManager.h"
namespace nexora::platform {
class Unsupported final : public IServiceManager {
  public:
    Result<bool> available() override {
        return Result<bool>::failure(ServiceError::Unsupported, "Service backend not built");
    }
    Result<ServiceInfo> inspect(const std::string &) override {
        return Result<ServiceInfo>::failure(ServiceError::Unsupported, "Service backend not built");
    }
    Result<bool> request(const std::string &, ServiceOperation) override { return available(); }
};
std::shared_ptr<IServiceManager> make_service_manager(std::vector<std::string>,
                                                      std::chrono::milliseconds) {
    return std::make_shared<Unsupported>();
}
} // namespace nexora::platform
