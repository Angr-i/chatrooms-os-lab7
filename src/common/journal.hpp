// Журнал операцій у форматі CSV: окремий файл для кожного процесу, однакові правила для всіх ролей.
#pragma once
#include <cstdio>
#include <mutex>
#include <string>

namespace journal {

// Поточний час у форматі 2026-12-13 14:05:01.123 (локальний).
std::string now_text();

class Journal {
public:
    Journal() = default;
    ~Journal();
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;

    // Створює <dir>/journal_<role>[_<tag>]_<pid>.csv із заголовком.
    bool open(const std::string& dir, const std::string& role, const std::string& tag = "");
    // Поля: time,pid,role,client_id,request_or_event,operation,result,object_id
    void write(const std::string& client_id, const std::string& request_or_event, const std::string& operation,
               const std::string& result, const std::string& object_id = "");
    const std::string& path() const { return path_; }

private:
    std::mutex mu_;
    std::FILE* f_ = nullptr;
    std::string role_;
    std::string path_;
    unsigned long pid_ = 0;
};

}  // namespace journal
