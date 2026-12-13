#include "journal.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <filesystem>

namespace journal {

std::string now_text() {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%03u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                  t.wSecond, t.wMilliseconds);
    return buf;
}

Journal::~Journal() {
    if (f_) std::fclose(f_);
}

bool Journal::open(const std::string& dir, const std::string& role, const std::string& tag) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    pid_ = GetCurrentProcessId();
    role_ = role;
    path_ = dir + "/journal_" + role + (tag.empty() ? "" : "_" + tag) + "_" + std::to_string(pid_) + ".csv";
    // "N" — дескриптор файла не успадковується дочірніми процесами (MSVCRT/UCRT)
    f_ = std::fopen(path_.c_str(), "wN");
    if (!f_) return false;
    std::fputs("time,pid,role,client_id,request_or_event,operation,result,object_id\n", f_);
    std::fflush(f_);
    return true;
}

void Journal::write(const std::string& client_id, const std::string& request_or_event, const std::string& operation,
                    const std::string& result, const std::string& object_id) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!f_) return;
    std::fprintf(f_, "%s,%lu,%s,%s,%s,%s,%s,%s\n", now_text().c_str(), pid_, role_.c_str(), client_id.c_str(),
                 request_or_event.c_str(), operation.c_str(), result.c_str(), object_id.c_str());
    std::fflush(f_);
}

}  // namespace journal
