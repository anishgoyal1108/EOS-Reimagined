#ifndef EOSR_PLATFORM_WIDE_TEXT_WIN32_H
#define EOSR_PLATFORM_WIDE_TEXT_WIN32_H

#include <string>

namespace eosr {
namespace platform {

// False for text that is not valid UTF-8, or not valid UTF-16.
bool utf8_to_wide(const std::string& text, std::wstring& out);
bool wide_to_utf8(const std::wstring& text, std::string& out);
// False for empty text too.
bool nonempty_utf8_to_wide(const std::string& text, std::wstring& out);
std::wstring strip_extended_prefix(const std::wstring& path);

} // namespace platform
} // namespace eosr

#endif
