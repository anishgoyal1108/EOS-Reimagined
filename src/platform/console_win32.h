#ifndef EOSR_PLATFORM_CONSOLE_WIN32_H
#define EOSR_PLATFORM_CONSOLE_WIN32_H

namespace eosr {
namespace platform {

// Lets a program with a window write to the console that called it, unless its output goes elsewhere already.
void use_calling_console();

} // namespace platform
} // namespace eosr

#endif
