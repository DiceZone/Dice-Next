#include "gb18030_decode.h"
#include "gb18030_table.h"
#include "legacy_import_resources.h"

#include <algorithm>
#include <cctype>
#include <system_error>
#include <vector>

namespace dice::legacy2 {
namespace fs = std::filesystem;

bool gb18030ToUtf8(std::string_view in, std::string& out) {
    return gb18030::decodeToUtf8(in, out);
}

namespace {

int hexValue(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool percentDecode(const std::string& name, std::string& raw, bool& high) {
    raw.clear();
    high = false;
    bool any = false;
    raw.reserve(name.size());
    for (size_t i = 0; i < name.size();) {
        if (name[i] == '%' && i + 2 < name.size()) {
            const int hi = hexValue(static_cast<unsigned char>(name[i + 1]));
            const int lo = hexValue(static_cast<unsigned char>(name[i + 2]));
            if (hi >= 0 && lo >= 0) {
                const unsigned char byte = static_cast<unsigned char>((hi << 4) | lo);
                raw += static_cast<char>(byte);
                if (byte >= 0x80) high = true;
                any = true;
                i += 3;
                continue;
            }
        }
        raw += name[i];
        ++i;
    }
    return any;
}

std::string normalizeSlashes(std::string name) {
    for (char& c : name) if (c == '\\') c = '/';
    while (name.size() >= 2 && name[0] == '.' && name[1] == '/') name.erase(0, 2);
    return name;
}

}  // namespace

std::string decodeLegacyName(std::string name) {
    name = normalizeSlashes(std::move(name));
    if (name.empty()) return name;
    std::string raw;
    bool high = false;
    if (percentDecode(name, raw, high) && high) {
        if (migration_resources::validUtf8(raw)) return raw;
        std::string out;
        if (gb18030ToUtf8(raw, out) && migration_resources::validUtf8(out)) return out;
    }
    if (migration_resources::validUtf8(name)) return name;
    std::string out;
    if (gb18030ToUtf8(name, out) && migration_resources::validUtf8(out)) return out;
    return {};
}

void repairEncodedNames(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec) || ec) return;
    std::vector<fs::path> paths;
    if (fs::is_directory(root, ec) && !ec) {
        for (fs::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
            if (ec) break;
            paths.push_back(it->path());
        }
    }
    paths.push_back(root);
    std::sort(paths.begin(), paths.end(), [](const fs::path& a, const fs::path& b) {
        return std::distance(a.begin(), a.end()) > std::distance(b.begin(), b.end());
    });
    for (const auto& path : paths) {
        const auto current = migration_resources::utf8(path.filename());
        const auto decoded = decodeLegacyName(current);
        if (decoded.empty() || decoded == current) continue;
        const auto filename = migration_resources::fromUtf8(decoded);
        if (filename != filename.filename() || decoded == "." || decoded == ".." ||
            decoded.find_first_of("/\\") != std::string::npos || decoded.find('\0') != std::string::npos) continue;
        const auto dest = path.parent_path() / filename;
        if (fs::exists(dest, ec) && !ec) continue;
        fs::rename(path, dest, ec);
    }
}

}  // namespace dice::legacy2
