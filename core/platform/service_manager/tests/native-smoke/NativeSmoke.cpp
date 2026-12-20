#include "ServiceManager.h"
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#endif
using namespace nexora::platform;
int main() {
    try {
#ifdef _WIN32
        const auto absent = "nexoradb-lifecycle-absent-" + std::to_string(GetCurrentProcessId());
        auto manager = make_service_manager({"EventLog", absent}, std::chrono::seconds(2));
        if (!manager->available())
            throw std::runtime_error("SCM unavailable");
        auto live = manager->inspect("EventLog");
        if (!live || !live.value->exists || live.value->executable.empty())
            throw std::runtime_error("Read-only native service inventory failed");
        auto missing = manager->inspect(absent);
        if (!missing || missing.value->exists || missing.value->state != ServiceState::NotInstalled)
            throw std::runtime_error("Missing-service mapping failed");
        auto denied = manager->request("unlisted-service", ServiceOperation::Start);
        if (denied || denied.error->code != ServiceError::InvalidConfiguration)
            throw std::runtime_error("Mutation allowlist failed");
        if (manager->inspect("../invalid"))
            throw std::runtime_error("Invalid service name accepted");
        auto wait = manager->wait_for(absent, ServiceState::Running, std::chrono::milliseconds(5));
        if (wait || wait.error->code != ServiceError::NotFound)
            throw std::runtime_error("Missing-service wait error failed");
        std::cout << "Native Windows SCM: availability, actual metadata/state, missing service, "
                     "allowlist, invalid name and wait error passed. No service modified.\n";
#else
        auto manager = make_service_manager({"nexoradb-lifecycle-test.service"});
        if (manager->inspect("../invalid"))
            throw std::runtime_error("Invalid name accepted");
        const char *authorization = std::getenv("NEXORA_SYSTEMD_TEST_AUTHORIZED");
        if (authorization && std::string(authorization) == "nexoradb-lifecycle-test.service") {
            const std::string name = "nexoradb-lifecycle-test.service";
            auto fixture = manager->inspect(name);
            if (!manager->available() || !fixture || !fixture.value->exists)
                throw std::runtime_error("Explicit isolated systemd fixture unavailable");
            auto transition = [&](ServiceOperation operation, ServiceState state) {
                if (!manager->request(name, operation) ||
                    !manager->wait_for(name, state, std::chrono::seconds(10)))
                    throw std::runtime_error("Isolated systemd transition failed");
            };
            transition(ServiceOperation::Start, ServiceState::Running);
            auto enabled = manager->request(name, ServiceOperation::Enable);
            auto configuration = manager->inspect(name);
            if (!enabled || !configuration ||
                configuration.value->startup != StartupType::Automatic)
                throw std::runtime_error("Isolated systemd enable failed");
            transition(ServiceOperation::Restart, ServiceState::Running);
            transition(ServiceOperation::Stop, ServiceState::Stopped);
            if (!manager->request(name, ServiceOperation::Disable))
                throw std::runtime_error("Isolated systemd disable failed");
            std::cout << "Isolated systemd fixture start/enable/restart/stop/disable passed.\n";
        }
        std::cout << "Native platform allowlist passed; use the opt-in isolated systemd target for "
                     "mutations.\n";
#endif
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
