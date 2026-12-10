#include "test_framework.h"
#include "common/libcurl_http.h"

#include <cstdlib>
#include <optional>
#include <string>

namespace {

void setEnvironment(const char* name, const std::optional<std::string>& value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value->c_str() : "");
#else
    if (value) ::setenv(name, value->c_str(), 1); else ::unsetenv(name);
#endif
}

} // namespace

TEST(LibcurlHttp, FailureCarriesLibcurlsOwnReason) {
    dice::http::Fetch request;
    request.url = "http://127.0.0.1:1/";   // nothing listens on port 1
    request.allowHttp = true;
    request.connectTimeoutSec = 5;
    const auto result = dice::http::fetch(request);
    ASSERT_TRUE(result.curlCode != 0);
    // The fixed curl text plus libcurl's detail, e.g. "...（Failed to connect to 127.0.0.1 port 1...）".
    ASSERT_TRUE(result.error.find("（") != std::string::npos);
    ASSERT_TRUE(result.error.find("127.0.0.1") != std::string::npos);
}

// Needs the network; run with DICENEXT_TEST_NETWORK_CA=<path to an unrelated CA PEM>.
TEST(LibcurlHttp, UnrelatedEnvironmentCaFallsBackToTheSystemStore) {
    const char* unrelated = std::getenv("DICENEXT_TEST_NETWORK_CA");
    if (!unrelated || !*unrelated) return;
    setEnvironment("CURL_CA_BUNDLE", std::string(unrelated));
    dice::http::Fetch request;
    request.url = "https://dl.dice.zone/healthz";
    const auto result = dice::http::fetch(request);
    setEnvironment("CURL_CA_BUNDLE", std::nullopt);
    ASSERT_EQ(result.curlCode, 0);
    ASSERT_EQ(result.http, 200);
}
