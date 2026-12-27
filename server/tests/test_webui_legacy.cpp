#include "test_framework.h"
#include "service/webui_legacy.h"

TEST(WebuiLegacy, RelativeLocationKeepsProxyPrefixAndQuery) {
    ASSERT_EQ(dice::webui::legacyEntryLocation("/v2/", ""), std::string("../"));
    ASSERT_EQ(dice::webui::legacyEntryLocation("/v1/index.html", "sso=bound"), std::string("../?sso=bound"));
    ASSERT_EQ(dice::webui::legacyEntryLocation("/v2", ""), std::string("./"));
    ASSERT_EQ(dice::webui::legacyEntryLocation("/v1", "a=1&b=2"), std::string("./?a=1&b=2"));
}
