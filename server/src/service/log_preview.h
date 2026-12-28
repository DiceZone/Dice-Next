#pragma once
// ─── Dice!Next — 面板日志预览 ─────────────────────────────────
// 面板内建的日志渲染器所需的数据：逐条消息、角色账号与图片地址。
// 字段沿用上传到日志站的名称（见 log_service.h 的 renderSealItems），差别在于：
//   id   — 消息在数据库里的编号，进行中的日志据此只取新消息；
//   图片 — 本地图片给出面板自己的地址，不上传、也不公开任何图片。

#include "../common/libcurl_http.h"
#include "../common/utils.h"
#include "../message/log_images.h"
#include "../message/qq_official_message.h"
#include "../storage/database.h"
#include "image_resource_service.h"

#include <drogon/utils/Utilities.h>
#include <nlohmann/json.hpp>
#include <sqlite_orm/sqlite_orm.h>

#include <algorithm>
#include <ctime>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace dice::log_preview {

namespace orm = sqlite_orm;
using json = nlohmann::json;

/// 网上的图片地址；不是网址时为空。"../" 这类相对路径不当成省略了协议的网址。
inline std::string remoteImageUrl(const std::string& ref) {
    return ref.starts_with('.') ? std::string() : qqmsg::imageUrl(ref);
}

/// 文件名放进地址；空格写成 %20，"+" 在路径里不代表空格。
inline std::string encodeName(const std::string& name) {
    std::string out;
    for (const char ch : drogon::utils::urlEncodeComponent(name)) out += ch == '+' ? std::string("%20") : std::string(1, ch);
    return out;
}

/// 存在本机的图片 → 面板能打开的地址；不是本机图片时为空。
/// @p recorded 表示这是记录日志时保存的引用；正文里的文字不可信，只认确实存在的图片资源。
inline std::string localImageUrl(const std::string& ref, bool recorded) {
    if (ref.empty() || !remoteImageUrl(ref).empty()) return "";
    if (auto resources = image_resources::current(); resources && resources->resolve(ref))
        return "/api/resources/images/content?id=" + encodeName(resources->canonicalReference(ref));
    if (!recorded) return "";
    std::string file = ref;
    std::replace(file.begin(), file.end(), '\\', '/');
    const bool asset = file.starts_with("data/assets/");
    if (const auto slash = file.find_last_of('/'); slash != std::string::npos) file.erase(0, slash + 1);
    if (file.empty()) return "";
    return (asset ? "/api/assets/" : "/api/logs/images/") + encodeName(file);
}

/// 消息内容，图片标记依次换成面板能打开的地址；没有地址的保留「[图片]」。
/// 保存在本机的图片优先：平台原图的地址会过期。
inline std::string content(const GameLogMessageRow& message) {
    const std::string text = qqmsg::normalizeLogFaces(message.content);
    const auto images = logimages::scan(text);
    if (images.empty()) return text;
    const auto refs = message.images.empty() ? json() : json::parse(message.images, nullptr, false);
    std::string out;
    std::size_t last = 0, index = 0;
    for (const auto& image : images) {
        out += text.substr(last, image.start - last);
        const std::string stored = refs.is_array() && index < refs.size() && refs[index].is_string()
            ? refs[index].get<std::string>() : std::string();
        std::string remote = remoteImageUrl(image.ref);
        if (remote.empty()) remote = remoteImageUrl(stored);
        std::string local = localImageUrl(stored, true);
        if (local.empty() && remote.empty()) local = localImageUrl(image.ref, false);
        // 平台图片沿用 CQ 码；面板内的地址不是完整网址，用「[图:地址]」。
        out += !local.empty() ? "[图:" + local + "]" : !remote.empty() ? qqmsg::imageCode(remote) : "[图片]";
        ++index;
        last = image.start + image.length;
    }
    return out + text.substr(last);
}

inline json item(const GameLogMessageRow& message, const std::set<std::string>& selfIds, const std::string& scene = {}) {
    const std::string uid = message.userId.empty() ? std::string("0") : message.userId;
    return json{
        {"id", message.id},
        {"nickname", message.sender},
        {"IMUserId", "QQ:" + uid},
        {"time", static_cast<long long>(utils::parseIsoUtcToEpoch(message.createdAt))},
        {"message", (scene.empty() ? std::string() : "〔场景：" + scene + "〕\n") + content(message)},
        {"isDice", selfIds.count(uid) > 0},
    };
}

/// 一份或多份日志里编号大于 @p after 的消息，按时间排列。
/// @p scenes 日志编号 → 场景名；单份日志不标场景，传空。
template <class Storage>
json items(Storage& storage, const std::vector<int>& logIds, int after, const std::set<std::string>& selfIds,
           const std::map<int, std::string>& scenes = {}) {
    std::vector<GameLogMessageRow> rows;
    for (const int logId : logIds) {
        auto part = storage.template get_all<GameLogMessageRow>(
            orm::where(orm::c(&GameLogMessageRow::logId) == logId and orm::c(&GameLogMessageRow::id) > after),
            orm::order_by(&GameLogMessageRow::id).asc());
        rows.insert(rows.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
    }
    if (logIds.size() > 1)
        std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.createdAt != b.createdAt ? a.createdAt < b.createdAt : a.id < b.id;
        });
    json out = json::array();
    for (const auto& row : rows) {
        const auto scene = scenes.find(row.logId);
        out.push_back(item(row, selfIds, scene == scenes.end() ? std::string() : scene->second));
    }
    return out;
}

/// 现有消息总数与最大编号。消息被撤回后总数会对不上，面板据此重新读取全部内容。
template <class Storage>
json summary(Storage& storage, const std::vector<int>& logIds) {
    int total = 0, lastId = 0;
    for (const int logId : logIds) {
        const auto match = orm::where(orm::c(&GameLogMessageRow::logId) == logId);
        total += storage.template count<GameLogMessageRow>(match);
        if (const auto newest = storage.max(&GameLogMessageRow::id, match)) lastId = (std::max)(lastId, *newest);
    }
    return json{{"total", total}, {"lastId", lastId}};
}

inline constexpr const char* kImageKeyUrl = "https://log-api.dice.zone/api/v2/rkey";

/// 新版 QQ 图床的图片地址需要附带约一小时更换一次的密钥。日志里存的早已过期，
/// 这里向官方日志站取当前可用的（公开的日志渲染器也用这一份），有效期内不重复取。
inline json imageKeys() {
    static std::mutex mutex;
    static json cached;
    std::lock_guard lock(mutex);
    const long long now = static_cast<long long>(std::time(nullptr));
    if (cached.is_object() && cached.value("expired_time", 0LL) > now + 60) return cached;
    dice::http::Fetch request;
    request.url = kImageKeyUrl;
    request.timeoutSec = 10;
    request.maxBytes = 64 * 1024;
    const auto response = dice::http::fetch(request);
    if (!response.ok()) return json::object();
    const auto data = json::parse(response.body, nullptr, false);
    if (!data.is_object()) return json::object();
    json keys = json::object();
    for (const char* name : {"private_rkey", "group_rkey"})
        if (const auto value = data.find(name); value != data.end() && value->is_string()) keys[name] = *value;
    if (const auto expires = data.find("expired_time"); expires != data.end() && expires->is_number_integer())
        keys["expired_time"] = *expires;
    cached = keys;
    return keys;
}

} // namespace dice::log_preview
