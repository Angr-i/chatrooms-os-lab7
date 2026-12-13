// Клієнт ChatRooms. Режими:
//   client --port 50707 --id A                 інтерактивний (команди з консолі)
//   client --port 50707 --id A --script f.txt  сценарій для інтеграційних тестів
//   client --port 50707 --bench N --count 50   тест навантаження T7 (з'єднання L1..LN)
#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "../common/console.hpp"
#include "../common/journal.hpp"
#include "../common/net.hpp"
#include "../common/protocol.hpp"
#include "bench.hpp"
#include "connection.hpp"

namespace {

struct Options {
    int port = proto::kDefaultPort;
    std::string id;
    std::string script;
    std::string logs = "logs";
    int retry_ms = 0;
    int bench_n = 0;
    int bench_count = 50;
    std::string bench_out;
};

std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

std::string trim(const std::string& s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::vector<std::string> words(const std::string& s) {
    std::istringstream in(s);
    std::vector<std::string> w;
    std::string x;
    while (in >> x) w.push_back(x);
    return w;
}

// Розбір команди користувача: "SEND M1 study Hello world" -> op=SEND, args={M1, study, "Hello world"}.
bool parse_command(const std::string& line, std::string& op, std::vector<std::string>& args) {
    auto w = words(line);
    if (w.empty()) return false;
    op = upper(w[0]);
    args.clear();
    if (op == "SEND") {
        if (w.size() < 4) {
            args.assign(w.begin() + 1, w.end());
            return true;
        }
        args = {w[1], w[2]};
        // текст — решта рядка після третього слова, з пробілами
        std::size_t pos = 0;
        for (int i = 0; i < 3; ++i) {
            pos = line.find_first_not_of(" \t", pos);
            pos = line.find_first_of(" \t", pos);
        }
        args.push_back(trim(line.substr(pos)));
        return true;
    }
    args.assign(w.begin() + 1, w.end());
    return true;
}

const char* status_name(Connection::Status s) {
    switch (s) {
        case Connection::Status::Ok: return "OK";
        case Connection::Status::Err: return "ERR";
        case Connection::Status::Timeout: return "TIMEOUT";
        case Connection::Status::Closed: return "CLOSED";
        case Connection::Status::Local: return "LOCAL";
    }
    return "?";
}

// ---- інтерактивний режим ----

void print_help() {
    console::out(
        "Команди: JOIN room | LEAVE room | SEND id room text | HISTORY room | PROBE token | SRVSTAT | QUIT\n"
        "         RAW <рядок протоколу> | HELP.  Кімнати: study, dev.  Події EVT друкуються одразу.");
}

int run_interactive(Connection& c) {
    print_help();
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);  // BOM, якщо команди подано через конвеєр
        line = trim(line);
        if (line.empty()) continue;
        if (c.closed()) break;
        std::string op;
        std::vector<std::string> args;
        if (!parse_command(line, op, args)) continue;
        if (op == "HELP") {
            print_help();
            continue;
        }
        if (op == "RAW") {
            c.raw(trim(line.substr(3)), proto::kReplyTimeoutMs);
            continue;
        }
        const auto r = c.request(op, args, proto::kReplyTimeoutMs);
        if (op == "QUIT" && r.status == Connection::Status::Ok) {
            c.wait_closed(2000);  // після BYE сервер закриває з'єднання першим (EOF)
            return 0;
        }
        if (r.status == Connection::Status::Closed) break;
    }
    // кінець вводу -> коректний QUIT
    if (!c.closed() && c.request("QUIT", {}, proto::kReplyTimeoutMs).status == Connection::Status::Ok)
        c.wait_closed(2000);
    return 0;
}

// ---- режим сценарію (тести T1–T6) ----

class Script {
public:
    explicit Script(Connection& c) : c_(c) {}
    ~Script() {
        for (HANDLE h : events_) CloseHandle(h);
    }

    int run(const std::string& path) {
        std::ifstream in(path);
        if (!in) {
            console::err("не вдалося відкрити сценарій " + path);
            return 2;
        }
        std::string line;
        int n = 0;
        while (std::getline(in, line)) {
            ++n;
            line = trim(line);
            if (line.empty() || line[0] == '#') continue;
            if (!step(line)) {
                fail("рядок " + std::to_string(n) + ": " + line);
                if (stop_) break;
            }
        }
        if (!aborted_ && !c_.closed() && c_.request("QUIT", {}, proto::kReplyTimeoutMs).status == Connection::Status::Ok)
            c_.wait_closed(2000);  // після BYE сервер закриває з'єднання першим (EOF)
        console::out("[" + c_.id() + "] SCRIPT " + (failures_ ? "FAIL (" + std::to_string(failures_) + ")" : "PASS"));
        return failures_ ? 1 : 0;
    }

private:
    void fail(const std::string& what) {
        ++failures_;
        console::out("[" + c_.id() + "] !! FAIL " + what);
    }

    HANDLE named_event(const std::string& name) {
        // Іменовані події Windows використовуються лише для узгодження кроків тестових сценаріїв,
        // а не для обміну прикладними даними.
        const std::wstring wname = L"Local\\lab7_" + std::wstring(name.begin(), name.end());
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, wname.c_str());
        if (h) events_.push_back(h);
        return h;
    }

    static int ms_arg(const std::vector<std::string>& w, std::size_t i, int def) {
        return w.size() > i ? std::atoi(w[i].c_str()) : def;
    }

    bool step(const std::string& line) {
        const auto w = words(line);
        const std::string cmd = upper(w[0]);
        if (cmd == "EXPECT") {
            // EXPECT OK [фрагмент] | EXPECT ERR КОД
            if (w.size() < 2) return false;
            const std::string want = upper(w[1]);
            if (want == "OK") {
                if (last_.status != Connection::Status::Ok) return false;
                return w.size() < 3 || last_.line.find(w[2]) != std::string::npos;
            }
            return last_.status == Connection::Status::Err && w.size() >= 3 && last_.code() == w[2];
        }
        if (cmd == "WAIT_EVT") return w.size() >= 2 && c_.wait_event(w[1], ms_arg(w, 2, proto::kReplyTimeoutMs));
        if (cmd == "NO_EVT") return w.size() >= 3 && c_.no_event(w[1], ms_arg(w, 2, 300));
        if (cmd == "EXPECT_CLOSED") return c_.wait_closed(ms_arg(w, 1, 5000));
        if (cmd == "SIGNAL") {
            HANDLE h = w.size() >= 2 ? named_event(w[1]) : nullptr;
            return h && SetEvent(h);
        }
        if (cmd == "WAIT_SIG") {
            HANDLE h = w.size() >= 2 ? named_event(w[1]) : nullptr;
            if (!h) return false;
            stop_ = true;  // якщо сигнал не прийшов, далі сценарій втрачає сенс
            const bool ok = WaitForSingleObject(h, static_cast<DWORD>(ms_arg(w, 2, 30000))) == WAIT_OBJECT_0;
            if (ok) stop_ = false;
            return ok;
        }
        if (cmd == "PRINT") {
            console::out("[" + c_.id() + "] " + trim(line.substr(5)));
            return true;
        }
        if (cmd == "ABORT") {
            // аварійне завершення процесу без QUIT
            console::out("[" + c_.id() + "] ABORT: завершення без QUIT");
            aborted_ = true;
            ExitProcess(9);
        }
        if (cmd == "RAW") {
            last_ = c_.raw(trim(line.substr(3)), proto::kReplyTimeoutMs);
            return last_.status == Connection::Status::Ok || last_.status == Connection::Status::Err;
        }
        if (cmd == "RAWLONG") {
            // RAWLONG <n>: кадр довжиною понад 512 байтів; сервер відповідає RES;0;ERR;BAD_REQUEST і від'єднує
            const int n = ms_arg(w, 1, 600);
            last_ = c_.raw("REQ;900;" + c_.id() + ";PROBE;" + std::string(static_cast<std::size_t>(n), 'x'),
                           proto::kReplyTimeoutMs, "0");
            return true;
        }
        std::string op;
        std::vector<std::string> args;
        parse_command(line, op, args);
        last_ = c_.request(op, args, proto::kReplyTimeoutMs);
        // Команда без EXPECT вважається успішною, якщо надійшла будь-яка відповідь.
        return last_.status == Connection::Status::Ok || last_.status == Connection::Status::Err;
    }

    Connection& c_;
    Connection::Reply last_;
    std::vector<HANDLE> events_;
    int failures_ = 0;
    bool stop_ = false;
    bool aborted_ = false;
};

void usage() {
    console::out(
        "usage: client --id A|B|C|L1..L10 [--port 50707] [--script file] [--logs logs] [--wait-server ms]\n"
        "       client --bench N [--count 50] [--port 50707] [--out results/bench.csv] [--wait-server ms]");
}

}  // namespace

int main(int argc, char** argv) {
    console::init();
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--port") o.port = std::atoi(next().c_str());
        else if (a == "--id") o.id = next();
        else if (a == "--script") o.script = next();
        else if (a == "--logs") o.logs = next();
        else if (a == "--wait-server") o.retry_ms = std::atoi(next().c_str());
        else if (a == "--bench") o.bench_n = std::atoi(next().c_str());
        else if (a == "--count") o.bench_count = std::atoi(next().c_str());
        else if (a == "--out") o.bench_out = next();
        else {
            usage();
            return 2;
        }
    }

    net::WsaGuard wsa;
    if (!wsa.ok()) {
        console::err("WSAStartup: " + std::to_string(wsa.error()));
        return 2;
    }

    if (o.bench_n > 0) return run_bench(o.port, o.bench_n, o.bench_count, o.bench_out, o.retry_ms);

    if (!proto::is_valid_client_id(o.id)) {
        usage();
        return 2;
    }
    journal::Journal j;
    j.open(o.logs, "client", o.id);
    console::out("[" + o.id + "] клієнт PID " + std::to_string(GetCurrentProcessId()));

    Connection c(o.id, true, &j);
    if (!c.connect(o.port, o.retry_ms)) return 4;
    const auto hello = c.request("HELLO", {}, proto::kReplyTimeoutMs);
    if (hello.status != Connection::Status::Ok) {
        console::out("[" + o.id + "] HELLO відхилено: " + status_name(hello.status) + " " + hello.code());
        return 3;
    }
    if (hello.fields.size() > 4) console::out("[" + o.id + "] під'єднано, PID сервера " + hello.fields[4]);

    if (!o.script.empty()) {
        Script s(c);
        return s.run(o.script);
    }
    return run_interactive(c);
}
