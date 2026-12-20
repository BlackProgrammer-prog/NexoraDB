#include "ServiceManager.h"
#include <cstdlib>
#include <gtest/gtest.h>

namespace nexora::platform {
TEST(IsolatedSystemd, ExplicitFixtureLifecycle) {
    const char *authorization = std::getenv("NEXORA_SYSTEMD_TEST_AUTHORIZED");
    if (!authorization || std::string(authorization) != "nexoradb-lifecycle-test.service")
        GTEST_SKIP()
            << "Only run in a disposable systemd container with explicit fixture authorization";
    auto manager =
        make_service_manager({"nexoradb-lifecycle-test.service"}, std::chrono::seconds(2));
    ASSERT_TRUE(manager->available());
    const std::string name = "nexoradb-lifecycle-test.service";
    auto info = manager->inspect(name);
    ASSERT_TRUE(info);
    ASSERT_TRUE(info.value->exists);
    ASSERT_TRUE(manager->request(name, ServiceOperation::Start));
    ASSERT_TRUE(manager->wait_for(name, ServiceState::Running, std::chrono::seconds(5)));
    info = manager->inspect(name);
    ASSERT_TRUE(info);
    EXPECT_FALSE(info.value->executable.empty());
    ASSERT_TRUE(manager->request(name, ServiceOperation::Enable));
    EXPECT_EQ(manager->inspect(name).value->startup, StartupType::Automatic);
    ASSERT_TRUE(manager->request(name, ServiceOperation::Restart));
    ASSERT_TRUE(manager->wait_for(name, ServiceState::Running, std::chrono::seconds(5)));
    ASSERT_TRUE(manager->request(name, ServiceOperation::Stop));
    ASSERT_TRUE(manager->wait_for(name, ServiceState::Stopped, std::chrono::seconds(5)));
    ASSERT_TRUE(manager->request(name, ServiceOperation::Disable));
}
} // namespace nexora::platform
