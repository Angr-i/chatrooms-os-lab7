// Зв'язок сервера з HistoryService через два анонімні канали (CreatePipe + CreateProcessW).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/journal.hpp"

class HelperLink {
public:
    explicit HelperLink(journal::Journal& j) : journal_(j) {}
    ~HelperLink();

    // Створює канали command (сервер -> помічник) і reply (помічник -> сервер), запускає history.exe
    // і чекає рядка READY. Викликається до створення сокетів, щоб вони не успадковувались.
    bool start(const std::wstring& exe_path, const std::string& data_dir, const std::string& logs_dir);

    // Синхронний виклик: надіслати <cmd>;<seq>;<args...> і дочекатися відповіді з тим самим seq.
    // Обмін серіалізований; тайм-аут, EOF або помилка каналу -> false (HELPER_ERROR для клієнта).
    bool call(const std::string& cmd, const std::vector<std::string>& args, std::vector<std::string>& reply,
              int timeout_ms);

    // END, закриття каналу команд, очікування завершення і коду виходу.
    void stop();

    bool alive();
    DWORD pid() const { return pid_; }

private:
    void reader_loop();
    void mark_dead(const std::string& why);
    bool write_line(const std::string& line);

    journal::Journal& journal_;
    HANDLE to_helper_ = nullptr;    // кінець запису каналу command (лише у сервера)
    HANDLE from_helper_ = nullptr;  // кінець читання каналу reply (лише у сервера)
    HANDLE process_ = nullptr;
    DWORD pid_ = 0;
    std::thread reader_;

    std::mutex call_mu_;  // один незавершений обмін із помічником
    std::mutex mu_;       // стан нижче
    std::condition_variable cv_;
    std::map<unsigned long, std::vector<std::string>> replies_;
    bool ready_ = false;
    bool dead_ = false;
    bool stopping_ = false;
    unsigned long seq_ = 0;
};
