#include "helper_link.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>

#include "../common/console.hpp"
#include "../common/protocol.hpp"

namespace {
void close_handle(HANDLE& h) {
    if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = nullptr;
}
}  // namespace

HelperLink::~HelperLink() { stop(); }

bool HelperLink::start(const std::wstring& exe_path, const std::string& data_dir, const std::string& logs_dir) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    sa.bInheritHandle = TRUE;

    HANDLE child_in = nullptr, child_out = nullptr, child_err = INVALID_HANDLE_VALUE;
    // command: сервер пише в to_helper_, помічник читає child_in (stdin)
    if (!CreatePipe(&child_in, &to_helper_, &sa, 0)) {
        console::err("CreatePipe(command): " + console::win_error_text(GetLastError()));
        return false;
    }
    // reply: помічник пише в child_out (stdout), сервер читає from_helper_
    if (!CreatePipe(&from_helper_, &child_out, &sa, 0)) {
        console::err("CreatePipe(reply): " + console::win_error_text(GetLastError()));
        close_handle(child_in);
        close_handle(to_helper_);
        return false;
    }
    // Кінці, що залишаються у сервера, не повинні успадковуватися — інакше EOF не настане.
    if (!SetHandleInformation(to_helper_, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(from_helper_, HANDLE_FLAG_INHERIT, 0)) {
        console::err("SetHandleInformation: " + console::win_error_text(GetLastError()));
        close_handle(child_in);
        close_handle(child_out);
        close_handle(to_helper_);
        close_handle(from_helper_);
        return false;
    }

    // stderr помічника — окремий успадковуваний файл діагностики (не протокольний stdout).
    std::error_code ec;
    std::filesystem::create_directories(logs_dir, ec);
    const std::wstring err_path = std::filesystem::absolute(logs_dir + "/history_stderr.log").wstring();
    child_err = CreateFileW(err_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (child_err == INVALID_HANDLE_VALUE) child_err = GetStdHandle(STD_ERROR_HANDLE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = child_in;
    si.hStdOutput = child_out;
    si.hStdError = child_err;

    // CreateProcessW може змінювати буфер командного рядка, тому він має бути змінюваним.
    const std::wstring data_abs = std::filesystem::absolute(data_dir).wstring();
    const std::wstring logs_abs = std::filesystem::absolute(logs_dir).wstring();
    std::wstring cmd = L"\"" + exe_path + L"\" --data \"" + data_abs + L"\" --logs \"" + logs_abs + L"\"";
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exe_path.c_str(), cmd_buf.data(), nullptr, nullptr, TRUE /*bInheritHandles*/,
                                   CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    const DWORD create_err = GetLastError();

    // Копії кінців, переданих дочірньому процесу, батько закриває одразу.
    close_handle(child_in);
    close_handle(child_out);
    if (child_err != GetStdHandle(STD_ERROR_HANDLE)) close_handle(child_err);

    if (!ok) {
        console::err("CreateProcessW(history.exe): " + console::win_error_text(create_err));
        close_handle(to_helper_);
        close_handle(from_helper_);
        return false;
    }
    process_ = pi.hProcess;
    pid_ = pi.dwProcessId;
    CloseHandle(pi.hThread);

    reader_ = std::thread(&HelperLink::reader_loop, this);

    std::unique_lock<std::mutex> lock(mu_);
    if (!cv_.wait_for(lock, std::chrono::seconds(5), [this] { return ready_ || dead_; }) || dead_) {
        lock.unlock();
        console::err("HistoryService не надіслав READY");
        stop();
        return false;
    }
    journal_.write("-", "-", "HELPER_START", "OK", std::to_string(pid_));
    return true;
}

void HelperLink::reader_loop() {
    proto::LineBuffer buf(proto::kMaxResponse);
    char tmp[2048];
    for (;;) {
        std::string line;
        const auto r = buf.next(line);
        if (r == proto::LineBuffer::Result::TooLong) {
            mark_dead("надто довгий рядок від помічника");
            return;
        }
        if (r == proto::LineBuffer::Result::Line) {
            auto f = proto::split(line, ';');
            std::lock_guard<std::mutex> lock(mu_);
            if (f[0] == "READY") {
                ready_ = true;
            } else if (f.size() >= 2 && proto::is_positive_int(f[1])) {
                replies_[std::stoul(f[1])] = std::move(f);
            } else {
                console::err("[server] некоректна відповідь помічника: " + line);
            }
            cv_.notify_all();
            continue;
        }
        DWORD got = 0;
        if (!ReadFile(from_helper_, tmp, sizeof(tmp), &got, nullptr) || got == 0) {
            const DWORD e = GetLastError();
            mark_dead(e == ERROR_BROKEN_PIPE ? "EOF каналу відповідей" : "ReadFile: " + console::win_error_text(e));
            return;
        }
        buf.append(tmp, got);
    }
}

void HelperLink::mark_dead(const std::string& why) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!dead_) {
        dead_ = true;
        if (!stopping_) {
            console::out("[server] HistoryService недоступний: " + why + " — залежні операції повертають HELPER_ERROR");
            journal_.write("-", "-", "HELPER_DOWN", "ERROR", why);
        }
    }
    cv_.notify_all();
}

bool HelperLink::write_line(const std::string& line) {
    const std::string data = line + "\n";
    const char* p = data.data();
    DWORD left = static_cast<DWORD>(data.size());
    while (left > 0) {
        DWORD sent = 0;
        if (!WriteFile(to_helper_, p, left, &sent, nullptr)) return false;  // ERROR_NO_DATA: читач закрив канал
        p += sent;
        left -= sent;
    }
    return true;
}

bool HelperLink::alive() {
    std::lock_guard<std::mutex> lock(mu_);
    return ready_ && !dead_;
}

bool HelperLink::call(const std::string& cmd, const std::vector<std::string>& args, std::vector<std::string>& reply,
                      int timeout_ms) {
    std::lock_guard<std::mutex> serial(call_mu_);
    unsigned long seq;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (dead_ || !to_helper_) return false;
        seq = ++seq_;
    }
    std::vector<std::string> parts{cmd, std::to_string(seq)};
    parts.insert(parts.end(), args.begin(), args.end());
    if (!write_line(proto::join(parts, ';'))) {
        mark_dead("WriteFile: " + console::win_error_text(GetLastError()));
        return false;
    }
    std::unique_lock<std::mutex> lock(mu_);
    const bool got = cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                  [&] { return replies_.count(seq) > 0 || dead_; });
    auto it = replies_.find(seq);
    if (it != replies_.end()) {
        reply = std::move(it->second);
        replies_.erase(it);
        return true;
    }
    lock.unlock();
    if (!got) mark_dead("тайм-аут відповіді " + std::to_string(timeout_ms) + " мс");  // результат невідомий
    return false;
}

void HelperLink::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_) return;
        stopping_ = true;
    }
    if (to_helper_) {
        std::lock_guard<std::mutex> serial(call_mu_);
        bool dead;
        {
            std::lock_guard<std::mutex> lock(mu_);
            dead = dead_;
        }
        if (!dead) write_line("END");
        close_handle(to_helper_);  // помічник побачить EOF, навіть якщо END не дійшов
    }
    if (process_) {
        // Потік-читач продовжує вичитувати канал, тому помічник не заблокується на записі.
        if (WaitForSingleObject(process_, 5000) == WAIT_TIMEOUT) {
            console::out("[server] HistoryService не завершився за 5 с — TerminateProcess");
            TerminateProcess(process_, 1);
            WaitForSingleObject(process_, 2000);
        }
        DWORD code = 0;
        GetExitCodeProcess(process_, &code);
        char code_text[48];
        std::snprintf(code_text, sizeof(code_text), code > 255 ? "0x%08lX" : "%lu", static_cast<unsigned long>(code));
        console::out("[server] HistoryService (PID " + std::to_string(pid_) + ") завершився з кодом " + code_text +
                     (code > 255 ? " (процес завершено примусово)" : ""));
        journal_.write("-", "-", "HELPER_EXIT", std::to_string(code), std::to_string(pid_));
        close_handle(process_);
    }
    if (reader_.joinable()) reader_.join();
    close_handle(from_helper_);
}
