#include "platform/console_win32.h"

#include <cstdio>

#include <windows.h>

namespace eosr {
namespace platform {

namespace {

bool goes_nowhere(DWORD stream) {
    const HANDLE handle = GetStdHandle(stream);
    return handle == 0 || handle == INVALID_HANDLE_VALUE || GetFileType(handle) == FILE_TYPE_UNKNOWN;
}

} // namespace

void use_calling_console() {
    const bool output_is_lost = goes_nowhere(STD_OUTPUT_HANDLE);
    const bool errors_are_lost = goes_nowhere(STD_ERROR_HANDLE);
    if ((!output_is_lost && !errors_are_lost) || !AttachConsole(ATTACH_PARENT_PROCESS)) {
        return;
    }
    if (output_is_lost && std::freopen("CONOUT$", "w", stdout) != 0) {
        std::setvbuf(stdout, 0, _IONBF, 0);
    }
    if (errors_are_lost && std::freopen("CONOUT$", "w", stderr) != 0) {
        std::setvbuf(stderr, 0, _IONBF, 0);
    }
}

} // namespace platform
} // namespace eosr
