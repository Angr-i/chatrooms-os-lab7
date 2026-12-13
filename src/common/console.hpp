// Потокобезпечний вивід у консоль (UTF-8), щоб рядки різних потоків не перемішувались.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>
#include <mutex>
#include <string>

namespace console {

inline std::mutex& mu() {
    static std::mutex m;
    return m;
}

inline void init() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
}

inline void out(const std::string& s) {
    std::lock_guard<std::mutex> lock(mu());
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

inline void err(const std::string& s) {
    std::lock_guard<std::mutex> lock(mu());
    std::fwrite(s.data(), 1, s.size(), stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

inline std::string win_error_text(DWORD code) {
    char* msg = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   code, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), reinterpret_cast<LPSTR>(&msg), 0, nullptr);
    std::string text = "error " + std::to_string(code);
    if (msg) {
        std::string m(msg);
        while (!m.empty() && (m.back() == '\n' || m.back() == '\r' || m.back() == '.')) m.pop_back();
        text += " (" + m + ")";
        LocalFree(msg);
    }
    return text;
}

}  // namespace console
