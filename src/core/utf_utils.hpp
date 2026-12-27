#pragma once

#include <string>
#include <string_view>

namespace mikavistation::core {

std::wstring utf8_to_wide(std::string_view utf8);
std::string wide_to_utf8(std::wstring_view wide);
std::string ascii_lower(std::string_view text);
std::string trim_ascii(std::string_view text);

}
