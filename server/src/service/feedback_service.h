#pragma once
#include <nlohmann/json.hpp>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <atomic>
#include <vector>

namespace dice::feedback {
using Json = nlohmann::json;
using Notify = std::function<void(const Json&, bool)>; // true: notify owner, false: notify submitter
// Path, ticket credential, BDC key of the bot (new reports only; empty without one), body.
using Transport = std::function<Json(const std::string&, const std::string&, const std::string&, const Json&)>;

// The bot an official report goes through. With a BDC key the service can verify the account;
// without one it is only what this program claims, and the service applies stricter limits.
struct Bot {
    std::string id, account, platform, key;
};
// What the running program contributes to an official report.
struct Host {
    std::function<std::vector<Bot>()> bots; // preferred one first
    std::function<Json(const std::string& adapter)> environment;
    std::function<std::string()> logs;
};

struct Sender {
    std::string platform, adapter, self, uid, name, group, version;
    bool master = false;
    bool privateChat = false;
    std::string native;
};

// A separate database keeps player reports and official credentials out of chat history.
class Center {
  public:
    Center();
    ~Center();
    Center(const Center&) = delete;
    void open(const std::string& database, Notify notify = {}, Transport transport = {});
    void connect(Host host); // call before start()
    void start();
    void stop();
    Json command(const Sender& sender, const std::string& args);
    Json panel(const Json& request);
    bool syncOne();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::thread worker_;
    std::atomic_bool stopping_{false};
};
} // namespace dice::feedback
