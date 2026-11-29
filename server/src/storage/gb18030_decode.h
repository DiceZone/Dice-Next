#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace dice::legacy2 {

bool gb18030ToUtf8(std::string_view in, std::string& out);
std::string decodeLegacyName(std::string name);
void repairEncodedNames(const std::filesystem::path& root);

}  // namespace dice::legacy2
