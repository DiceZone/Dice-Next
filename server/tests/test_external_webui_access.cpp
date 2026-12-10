#include "test_framework.h"
#include "service/external_webui_access.h"

using dice::webui::ExternalDecision;
using dice::webui::ExternalPanelAccess;
using dice::webui::evaluateExternalAccess;
using dice::webui::isLoopbackHost;
using dice::webui::isLoopbackIp;
using dice::webui::isProtocolExemptPath;

namespace dice::webui {
inline std::ostream& operator<<(std::ostream& os, ExternalDecision d) {
    switch (d) {
        case ExternalDecision::Allow: return os << "Allow";
        case ExternalDecision::DenyDisabled: return os << "DenyDisabled";
        case ExternalDecision::DenySetupLocalOnly: return os << "DenySetupLocalOnly";
    }
    return os << "Unknown";
}
} // namespace dice::webui

TEST(ExternalWebuiAccess, LoopbackDetectionCoversV4V6AndHostnames) {
    ASSERT_TRUE(isLoopbackIp("127.0.0.1"));
    ASSERT_TRUE(isLoopbackIp("::1"));
    ASSERT_TRUE(isLoopbackIp("0:0:0:0:0:0:0:1"));
    ASSERT_TRUE(isLoopbackIp("::ffff:127.0.0.1"));
    ASSERT_FALSE(isLoopbackIp("192.168.1.10"));
    ASSERT_FALSE(isLoopbackIp("10.0.0.2"));

    ASSERT_TRUE(isLoopbackHost("127.0.0.1"));
    ASSERT_TRUE(isLoopbackHost("LOCALHOST"));
    ASSERT_TRUE(isLoopbackHost("::1"));
    ASSERT_FALSE(isLoopbackHost("0.0.0.0"));
}

TEST(ExternalWebuiAccess, ProtocolAndMediaRoutesStayExemptWhenDisabled) {
    ASSERT_TRUE(isProtocolExemptPath("/qq-official/webhook"));
    ASSERT_TRUE(isProtocolExemptPath("/mcp"));
    ASSERT_TRUE(isProtocolExemptPath("/media/images/abc123"));
    ASSERT_TRUE(isProtocolExemptPath("/api/chat/images/foo.png"));
    ASSERT_FALSE(isProtocolExemptPath("/"));
    ASSERT_FALSE(isProtocolExemptPath("/api/dashboard/stats"));
    ASSERT_FALSE(isProtocolExemptPath("/api/auth/login"));

    ASSERT_EQ(
        evaluateExternalAccess({false, true, true, false, "/qq-official/webhook"}),
        ExternalDecision::Allow);
    ASSERT_EQ(
        evaluateExternalAccess({false, true, true, false, "/mcp"}),
        ExternalDecision::Allow);
    ASSERT_EQ(
        evaluateExternalAccess({false, true, true, false, "/media/images/tok"}),
        ExternalDecision::Allow);
}

TEST(ExternalWebuiAccess, DisablingBlocksExternalPanelAndApiImmediatelyWhileAllowingLoopback) {
    ASSERT_EQ(
        evaluateExternalAccess({false, false, true, false, "/"}),
        ExternalDecision::DenyDisabled);
    ASSERT_EQ(
        evaluateExternalAccess({false, false, true, false, "/api/dashboard/stats"}),
        ExternalDecision::DenyDisabled);
    ASSERT_EQ(
        evaluateExternalAccess({false, false, true, false, "/api/auth/status"}),
        ExternalDecision::DenyDisabled);
    ASSERT_EQ(
        evaluateExternalAccess({false, false, true, true, "/"}),
        ExternalDecision::Allow);
    ASSERT_EQ(
        evaluateExternalAccess({false, false, true, true, "/api/dashboard/stats"}),
        ExternalDecision::Allow);
}

TEST(ExternalWebuiAccess, LocalSetupOnlyBlocksExternalUntilPasswordIsSet) {
    ASSERT_EQ(
        evaluateExternalAccess({true, true, false, false, "/"}),
        ExternalDecision::DenySetupLocalOnly);
    ASSERT_EQ(
        evaluateExternalAccess({true, true, false, false, "/api/auth/setup"}),
        ExternalDecision::DenySetupLocalOnly);
    ASSERT_EQ(
        evaluateExternalAccess({true, true, false, false, "/api/auth/status"}),
        ExternalDecision::Allow);
    ASSERT_EQ(
        evaluateExternalAccess({true, true, false, true, "/api/auth/setup"}),
        ExternalDecision::Allow);
    // Once password is set locally, external browser access works normally.
    ASSERT_EQ(
        evaluateExternalAccess({true, true, true, false, "/"}),
        ExternalDecision::Allow);
}

TEST(ExternalWebuiAccess, DisablingDisconnectsActiveExternalStreamsImmediately) {
    auto& access = ExternalPanelAccess::instance();
    access.configure(true, false);

    int closedCount = 0;
    const auto id1 = access.registerExternalStream([&] { ++closedCount; });
    const auto id2 = access.registerExternalStream([&] { ++closedCount; });
    ASSERT_EQ(access.activeExternalStreamCount(), size_t(2));

    access.setAllowExternal(false);
    ASSERT_FALSE(access.allowExternal());
    ASSERT_EQ(closedCount, 2);
    ASSERT_EQ(access.activeExternalStreamCount(), size_t(0));

    // Re-enabling preserves clean state and unregisters safely.
    access.unregisterExternalStream(id1);
    access.unregisterExternalStream(id2);
    access.setAllowExternal(true);
    ASSERT_TRUE(access.allowExternal());
}
