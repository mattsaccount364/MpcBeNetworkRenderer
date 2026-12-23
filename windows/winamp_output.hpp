#pragma once
#include <cstdint>
#include <windows.h>

namespace netaudio::win {
struct WinampOutput {
    int version;
    char *description;
    std::intptr_t id;
    HWND window;
    HINSTANCE instance;
    void(__cdecl *config)(HWND);
    void(__cdecl *about)(HWND);
    void(__cdecl *init)();
    void(__cdecl *quit)();
    int(__cdecl *open)(int, int, int, int, int);
    void(__cdecl *close)();
    int(__cdecl *write)(char *, int);
    int(__cdecl *can_write)();
    int(__cdecl *is_playing)();
    int(__cdecl *pause)(int);
    void(__cdecl *volume)(int);
    void(__cdecl *pan)(int);
    void(__cdecl *flush)(int);
    int(__cdecl *output_time)();
    int(__cdecl *written_time)();
};
} // namespace netaudio::win
