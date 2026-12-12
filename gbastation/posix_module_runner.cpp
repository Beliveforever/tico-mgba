#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>

int main(int argc, char** argv) {
    std::error_code error;
    const auto program = std::filesystem::canonical(argv[0], error);
    if (error) return 1;
    const auto path = program.parent_path() / WOPLAY_LIBRARY_NAME;
    void* module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!module) {
        std::fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    using Run = int (*)(int, char**);
    const auto run = reinterpret_cast<Run>(dlsym(module, "woplay_core_run_v1"));
    int result = 1;
    if (!run) std::fprintf(stderr, "%s\n", dlerror());
    else if (argc == 2 && std::strcmp(argv[1], "--verify-module") == 0) result = 0;
    else result = run(argc, argv);
    dlclose(module);
    return result;
}
