#include <cstdio>
#include <string>

#include "ui/companion_window.h"

int main(int argc, char** argv) {
    const bool smoke_test = argc == 2 && std::string(argv[1]) == "--smoke-test";
    if (argc > 1 && !smoke_test) {
        std::fprintf(stderr, "This program is a window. The commands are in eosr-companion.\n");
        return 2;
    }
    return eosr::ui::run_companion_window(smoke_test);
}
