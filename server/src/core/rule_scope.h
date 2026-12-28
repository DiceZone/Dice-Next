#pragma once
// 当前线程正在处理的消息所用的规则。同义词、默认值、算式都先按它解析，
// 因此各群使用不同规则时互不影响。没有设置时只用全局表。
#include <map>
#include <memory>
#include <string>
#include <utility>

#include "rule_pack.h"

namespace dice::rule_scope {

struct Frame {
    std::string key;                                   // 平台账号、窗口、玩家；相同则沿用
    std::shared_ptr<const rule_pack::Rule> rule;
    std::map<std::string, int>* sample = nullptr;   // 编辑器试运行时代替人物卡
    const Frame* previous = nullptr;
};

inline const Frame*& current() {
    thread_local const Frame* frame = nullptr;
    return frame;
}
inline const rule_pack::Rule* rule() { return current() ? current()->rule.get() : nullptr; }
/// 试运行时的人物卡；平时为空。
inline std::map<std::string, int>* sample() { return current() ? current()->sample : nullptr; }
/// 旧格式规则（没有属性表和检定）自带切换关键字时，仍为没有切换规则的群补上内置没有的名称。
/// 与同义词表一样由 rulesLock() 保护。
inline rule_pack::Rule& legacyNames() {
    static rule_pack::Rule names;
    return names;
}

/// 本线程最近处理的消息来自哪个账号；插件读写人物卡时只带平台与群号，用它找到该群的设置。
struct Origin { std::string platform, adapterId, targetId; };
inline Origin& origin() {
    thread_local Origin value;
    return value;
}

class Guard {
public:
    explicit Guard(Frame frame) : frame_(std::move(frame)) {
        frame_.previous = current();
        current() = &frame_;
    }
    ~Guard() { current() = frame_.previous; }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
private:
    Frame frame_;
};

}  // namespace dice::rule_scope
