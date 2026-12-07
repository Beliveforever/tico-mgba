#define NOMINMAX
#include <windows.h>
#include <SDL.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

int main(int argc, char** argv) {
    std::vector<wchar_t> executable(32768);
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) return 1;
    const auto path = std::filesystem::path(executable.data()).parent_path() / WOPLAY_DLL_NAME;
    const auto module = LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) {
        std::fprintf(stderr, "Could not load WoPlay core DLL (Windows error %lu)\n", GetLastError());
        return 1;
    }
    using Run = int (*)(int, char**);
    const auto run = reinterpret_cast<Run>(GetProcAddress(module, "woplay_core_run_v1"));
    int result = 1;
    if (!run) std::fputs("WoPlay core session entry v1 missing\n", stderr);
    else if (argc == 2 && std::strcmp(argv[1], "--verify-module") == 0) result = 0;
    else result = run(argc, argv);
    FreeLibrary(module);
    return result;
}
