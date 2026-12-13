// ChatServer — сервер варіанта 6 «Локальні кімнати чату ChatRooms».
// IPC 1: TCP loopback 127.0.0.1:<port> з клієнтами, модель «потік на з'єднання».
// IPC 2: два анонімні канали до HistoryService (див. helper_link.cpp).
// Сервер — єдиний власник стану: прив'язки client_id, членство в кімнатах, прийняті msg_id.
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../common/console.hpp"
#include "../common/journal.hpp"
#include "../common/net.hpp"
#include "../common/protocol.hpp"
#include "../common/sysstat.hpp"
#include "helper_link.hpp"

namespace {

struct Session {
    SOCKET sock = INVALID_SOCKET;
    unsigned long conn_no = 0;
    std::mutex write_mu;  // один писач у сокет: RES та EVT з різних потоків не перемішуються
    bool closed = false;  // під write_mu
    // Поля нижче змінює лише потік цього з'єднання.
    bool hello = false;
    std::string id;
    std::set<long> used_request_ids;
};
using SessionPtr = std::shared_ptr<Session>;

journal::Journal g_journal;
HelperLink* g_helper = nullptr;
bool g_quiet = false;
std::atomic<bool> g_stop{false};
std::atomic<SOCKET> g_listener{INVALID_SOCKET};

// Спільний стан сервера. g_state_mu не утримується під час введення-виведення.
std::mutex g_state_mu;
std::map<std::string, SessionPtr> g_by_id;                // client_id -> з'єднання
std::map<std::string, std::set<std::string>> g_members;  // кімната -> client_id
std::set<std::string> g_msg_ids;                          // прийняті та зарезервовані msg_id
std::map<std::string, std::size_t> g_room_msgs;           // кількість повідомлень у кімнаті
std::set<SessionPtr> g_sessions;                          // усі відкриті з'єднання

// Порядок SEND: збереження в HistoryService і розсилка виконуються як одна послідовна дія,
// тому порядок EVT;MESSAGE збігається з порядком у history.csv.
std::mutex g_send_order_mu;

std::mutex g_threads_mu;
std::condition_variable g_threads_cv;
int g_threads = 0;

void say(const std::string& s) {
    if (!g_quiet) console::out("[server] " + s);
}

// Надіслати рядок одному клієнту. Помилка або SO_SNDTIMEO (повільний одержувач) -> від'єднання.
bool send_to(const SessionPtr& s, const std::string& line) {
    if (line.size() + 1 > proto::kMaxResponse) {
        console::err("[server] кадр перевищує 4096 байтів, не надіслано");
        return false;
    }
    std::lock_guard<std::mutex> lock(s->write_mu);
    if (s->closed) return false;
    if (net::send_line(s->sock, line + "\n")) return true;
    const int e = WSAGetLastError();
    s->closed = true;
    shutdown(s->sock, SD_BOTH);  // потік з'єднання отримає помилку recv і звільнить ресурси
    if (!g_stop) {
        const std::string who = s->id.empty() ? "#" + std::to_string(s->conn_no) : s->id;
        console::out("[server] запис клієнту " + who + " не вдався (" + net::wsa_error_text(e) + ") — від'єдную");
        g_journal.write(s->id, "-", "WRITE", e == WSAETIMEDOUT ? "SLOW_CLIENT_DISCONNECT" : "WRITE_ERROR");
    }
    return false;
}

void broadcast(const std::vector<SessionPtr>& targets, const std::string& line) {
    for (const auto& t : targets) send_to(t, line);
}

std::vector<SessionPtr> sessions_of(const std::set<std::string>& ids, const std::string& except) {
    std::vector<SessionPtr> out;
    for (const auto& id : ids) {
        if (id == except) continue;
        auto it = g_by_id.find(id);
        if (it != g_by_id.end()) out.push_back(it->second);
    }
    return out;
}

void reply_ok(const SessionPtr& s, const std::string& rid, const std::string& op, const std::vector<std::string>& data,
              const std::string& object = "") {
    std::vector<std::string> parts{"RES", rid, "OK"};
    parts.insert(parts.end(), data.begin(), data.end());
    send_to(s, proto::join(parts, ';'));
    g_journal.write(s->id, rid, op, "OK", object);
    say((s->id.empty() ? "?" : s->id) + " #" + rid + " " + op + (object.empty() ? "" : " " + object) + " -> OK");
}

void reply_err(const SessionPtr& s, const std::string& rid, const std::string& op, const std::string& code,
               const std::string& object = "") {
    send_to(s, "RES;" + rid + ";ERR;" + code);
    g_journal.write(s->id, rid, op, "ERR_" + code, object);
    say((s->id.empty() ? "?" : s->id) + " #" + rid + " " + op + (object.empty() ? "" : " " + object) + " -> ERR " +
        code);
}

// ---- операції ----

void op_hello(const SessionPtr& s, const std::string& rid, const std::string& client) {
    if (s->hello) return reply_err(s, rid, "HELLO", "BAD_STATE");
    if (!proto::is_valid_client_id(client)) return reply_err(s, rid, "HELLO", "BAD_REQUEST", client);
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        if (g_by_id.count(client)) {
            // одночасний повторний ID відхиляється; лог пише відповідь
        } else {
            g_by_id[client] = s;
            s->hello = true;
            s->id = client;
        }
    }
    if (!s->hello) return reply_err(s, rid, "HELLO", "DUPLICATE", client);
    reply_ok(s, rid, "HELLO", {client, std::to_string(GetCurrentProcessId())}, client);
}

void op_probe(const SessionPtr& s, const std::string& rid, const std::string& token) {
    if (!proto::is_valid_token(token)) return reply_err(s, rid, "PROBE", "BAD_REQUEST");
    std::vector<std::string> rep;
    // PROBE проходить обидва IPC: TCP до сервера і канал до HistoryService
    if (g_helper->call("PROBE", {token}, rep, proto::kReplyTimeoutMs) && rep[0] == "ACK" && rep.size() == 3 &&
        rep[2] == token)
        return reply_ok(s, rid, "PROBE", {token}, token);
    reply_err(s, rid, "PROBE", "HELPER_ERROR", token);
}

void op_join(const SessionPtr& s, const std::string& rid, const std::string& room) {
    if (!proto::is_known_room(room)) return reply_err(s, rid, "JOIN", "NOT_FOUND", room);
    std::vector<SessionPtr> others;
    std::string members;
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        auto& m = g_members[room];
        if (m.count(s->id)) return reply_err(s, rid, "JOIN", "DUPLICATE", room);
        if (m.size() >= proto::kMaxList) return reply_err(s, rid, "JOIN", "BUSY", room);
        m.insert(s->id);
        others = sessions_of(m, s->id);
        members = proto::join(std::vector<std::string>(m.begin(), m.end()), ',');
    }
    broadcast(others, "EVT;JOIN;" + room + ";" + s->id);
    reply_ok(s, rid, "JOIN", {room, members}, room);
}

void op_leave(const SessionPtr& s, const std::string& rid, const std::string& room) {
    if (!proto::is_known_room(room)) return reply_err(s, rid, "LEAVE", "NOT_FOUND", room);
    std::vector<SessionPtr> others;
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        auto& m = g_members[room];
        if (!m.erase(s->id)) return reply_err(s, rid, "LEAVE", "CONFLICT", room);
        others = sessions_of(m, s->id);
    }
    broadcast(others, "EVT;LEAVE;" + room + ";" + s->id);
    reply_ok(s, rid, "LEAVE", {room}, room);
}

void op_send(const SessionPtr& s, const std::string& rid, const std::string& msg_id, const std::string& room,
             const std::string& text) {
    if (!proto::is_valid_token(msg_id) || !proto::is_valid_text(text))
        return reply_err(s, rid, "SEND", "BAD_REQUEST", msg_id);
    if (!proto::is_known_room(room)) return reply_err(s, rid, "SEND", "NOT_FOUND", msg_id);

    std::lock_guard<std::mutex> order(g_send_order_mu);
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        if (!g_members[room].count(s->id)) return reply_err(s, rid, "SEND", "CONFLICT", msg_id);
        if (g_msg_ids.count(msg_id)) return reply_err(s, rid, "SEND", "DUPLICATE", msg_id);
        if (g_room_msgs[room] >= proto::kMaxList) return reply_err(s, rid, "SEND", "BUSY", msg_id);
        g_msg_ids.insert(msg_id);  // резерв: стан змінюється остаточно лише після ACK
        ++g_room_msgs[room];
    }
    std::vector<std::string> rep;
    const bool called = g_helper->call("SAVE", {msg_id, room, s->id, text}, rep, proto::kReplyTimeoutMs);
    if (!called || rep[0] != "ACK") {
        {
            std::lock_guard<std::mutex> lock(g_state_mu);  // відкат резерву: неуспішна операція не змінює стан
            g_msg_ids.erase(msg_id);
            --g_room_msgs[room];
        }
        std::string code = "HELPER_ERROR";
        if (called && rep[0] == "NAK" && rep.size() >= 3 && (rep[2] == "DUPLICATE" || rep[2] == "BUSY")) code = rep[2];
        return reply_err(s, rid, "SEND", code, msg_id);
    }
    std::vector<SessionPtr> others;
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        others = sessions_of(g_members[room], s->id);  // чинні учасники на момент розсилки
    }
    const std::string evt = "EVT;MESSAGE;" + room + ";" + msg_id + ";" + s->id + ";" + text;
    broadcast(others, evt);
    g_journal.write(s->id, "EVT", "MESSAGE", "DELIVERED_" + std::to_string(others.size()), msg_id);
    reply_ok(s, rid, "SEND", {msg_id}, msg_id);
}

void op_history(const SessionPtr& s, const std::string& rid, const std::string& room) {
    if (!proto::is_known_room(room)) return reply_err(s, rid, "HISTORY", "NOT_FOUND", room);
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        if (!g_members[room].count(s->id)) return reply_err(s, rid, "HISTORY", "CONFLICT", room);
    }
    std::vector<std::string> rep;
    if (!g_helper->call("GET", {room}, rep, proto::kReplyTimeoutMs) || rep[0] != "HIST")
        return reply_err(s, rid, "HISTORY", "HELPER_ERROR", room);
    reply_ok(s, rid, "HISTORY", {room, rep.size() >= 3 ? rep[2] : ""}, room);
}

void op_srvstat(const SessionPtr& s, const std::string& rid) {
    char cpu[32];
    std::snprintf(cpu, sizeof(cpu), "%.1f", sysstat::process_cpu_ms());
    reply_ok(s, rid, "SRVSTAT",
             {cpu, std::to_string(sysstat::working_set_kb()), std::to_string(sysstat::process_cycles())});
}

// Повертає false, якщо сеанс завершено командою QUIT.
bool handle_request(const SessionPtr& s, const std::string& line) {
    const auto f = proto::split(line, ';');
    const std::string rid = (f.size() > 1 && proto::is_positive_int(f[1])) ? f[1] : "0";
    if (f[0] != "REQ" || f.size() < 4 || rid == "0") {
        reply_err(s, rid, "?", "BAD_REQUEST");
        return true;
    }
    const long id = std::stol(rid);
    if (!s->used_request_ids.insert(id).second) {  // request_id унікальний у межах з'єднання
        reply_err(s, rid, f[3], "BAD_REQUEST", "repeated request_id");
        return true;
    }
    const std::string& client = f[2];
    const std::string& op = f[3];
    const std::vector<std::string> args(f.begin() + 4, f.end());

    if (!s->hello && op != "HELLO") {
        reply_err(s, rid, op, "BAD_STATE");
        return true;
    }
    if (s->hello && client != s->id) {
        reply_err(s, rid, op, "BAD_REQUEST", "client_id mismatch");
        return true;
    }
    auto need = [&](std::size_t n) {
        if (args.size() == n) return true;
        reply_err(s, rid, op, "BAD_REQUEST", "argument count");
        return false;
    };

    if (op == "HELLO") {
        if (need(0)) op_hello(s, rid, client);
    } else if (op == "PROBE") {
        if (need(1)) op_probe(s, rid, args[0]);
    } else if (op == "JOIN") {
        if (need(1)) op_join(s, rid, args[0]);
    } else if (op == "LEAVE") {
        if (need(1)) op_leave(s, rid, args[0]);
    } else if (op == "SEND") {
        if (need(3)) op_send(s, rid, args[0], args[1], args[2]);
    } else if (op == "HISTORY") {
        if (need(1)) op_history(s, rid, args[0]);
    } else if (op == "SRVSTAT") {
        if (need(0)) op_srvstat(s, rid);
    } else if (op == "QUIT") {
        if (need(0)) {
            reply_ok(s, rid, "QUIT", {"BYE"});
            return false;
        }
    } else {
        reply_err(s, rid, op, "UNKNOWN_OP");
    }
    return true;
}

// Звільнити ресурси з'єднання: прив'язку ID, членство (EVT;LEAVE іншим), сокет.
void release_session(const SessionPtr& s, const std::string& reason) {
    std::vector<std::pair<std::string, std::vector<SessionPtr>>> leaves;
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        if (s->hello) {
            auto it = g_by_id.find(s->id);
            if (it != g_by_id.end() && it->second == s) g_by_id.erase(it);
            for (auto& [room, members] : g_members)
                if (members.erase(s->id)) leaves.emplace_back(room, sessions_of(members, s->id));
        }
        g_sessions.erase(s);
    }
    for (const auto& [room, others] : leaves) broadcast(others, "EVT;LEAVE;" + room + ";" + s->id);
    {
        std::lock_guard<std::mutex> lock(s->write_mu);
        s->closed = true;
        closesocket(s->sock);
    }
    const std::string who = s->hello ? s->id : "#" + std::to_string(s->conn_no);
    console::out("[server] клієнт " + who + " від'єднався: " + reason +
                 (leaves.empty() ? "" : ", членство в " + std::to_string(leaves.size()) + " кімн. вилучено"));
    g_journal.write(s->id, "-", "DISCONNECT", reason);
}

void serve_client(SessionPtr s) {
    net::SocketReader reader(s->sock, proto::kMaxRequest);
    std::string reason;
    for (;;) {
        std::string line;
        const auto st = reader.read_line(line);  // без тайм-ауту: неактивний сеанс не є помилкою
        if (st == net::ReadStatus::Line) {
            if (!handle_request(s, line)) {
                reason = "QUIT";
                break;
            }
            continue;
        }
        if (st == net::ReadStatus::TooLong) {
            reply_err(s, "0", "?", "BAD_REQUEST", "frame > 512 bytes");
            reason = "FRAME_TOO_LONG";
        } else if (st == net::ReadStatus::Eof) {
            reason = "EOF";
        } else {
            reason = "RECV_ERROR " + net::wsa_error_text(reader.last_error());
        }
        break;
    }
    release_session(s, reason);
    std::lock_guard<std::mutex> lock(g_threads_mu);
    --g_threads;
    g_threads_cv.notify_all();
}

void request_stop() {
    if (g_stop.exchange(true)) return;
    const SOCKET l = g_listener.exchange(INVALID_SOCKET);
    if (l != INVALID_SOCKET) closesocket(l);  // розблокує accept у головному потоці
}

BOOL WINAPI on_console_ctrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        console::out("[server] отримано Ctrl+C — коректне завершення");
        request_stop();
        if (type == CTRL_CLOSE_EVENT) Sleep(3000);  // дати головному потоку завершити помічника
        return TRUE;
    }
    return FALSE;
}

void print_state() {
    std::lock_guard<std::mutex> lock(g_state_mu);
    std::string s = "стан: з'єднань " + std::to_string(g_sessions.size()) + ", клієнти:";
    for (const auto& [id, _] : g_by_id) s += " " + id;
    for (const auto& [room, m] : g_members)
        s += "; " + room + "=[" + proto::join(std::vector<std::string>(m.begin(), m.end()), ',') + "]";
    s += "; повідомлень " + std::to_string(g_msg_ids.size());
    console::out("[server] " + s);
}

std::wstring exe_dir() {
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n < buf.size()) break;
        buf.resize(buf.size() * 2);
    }
    return std::filesystem::path(buf.data()).parent_path().wstring();
}

void usage() { console::out("usage: server [--port 50707] [--data data] [--logs logs] [--quiet]"); }

}  // namespace

int main(int argc, char** argv) {
    console::init();
    int port = proto::kDefaultPort;
    std::string data_dir = "data", logs_dir = "logs";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) port = std::atoi(argv[++i]);
        else if (a == "--data" && i + 1 < argc) data_dir = argv[++i];
        else if (a == "--logs" && i + 1 < argc) logs_dir = argv[++i];
        else if (a == "--quiet") g_quiet = true;
        else {
            usage();
            return 2;
        }
    }
    if (port <= 0 || port > 65535) {
        usage();
        return 2;
    }
    for (const auto& r : proto::rooms()) g_members[r];

    if (!g_journal.open(logs_dir, "server")) console::err("[server] не вдалося відкрити журнал у " + logs_dir);
    console::out("[server] ChatServer PID " + std::to_string(GetCurrentProcessId()));
    g_journal.write("-", "-", "START", "OK", std::to_string(port));

    // 1) Помічник запускається до створення сокетів: дочірній процес не успадкує listening socket.
    HelperLink helper(g_journal);
    g_helper = &helper;
    if (!helper.start(exe_dir() + L"\\history.exe", data_dir, logs_dir)) {
        console::err("[server] не вдалося запустити HistoryService");
        g_journal.write("-", "-", "HELPER_START", "ERROR");
        return 1;
    }
    console::out("[server] HistoryService запущено, PID " + std::to_string(helper.pid()) + " (2 анонімні канали)");

    // 2) TCP loopback.
    net::WsaGuard wsa;
    if (!wsa.ok()) {
        console::err("[server] WSAStartup: " + std::to_string(wsa.error()));
        return 1;
    }
    SOCKET listener = net::make_tcp_socket();
    if (listener == INVALID_SOCKET) {
        console::err("[server] socket: " + net::wsa_error_text(WSAGetLastError()));
        return 1;
    }
    BOOL excl = TRUE;  // не дозволити іншому процесу перехопити той самий порт
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    InetPtonA(AF_INET, "127.0.0.1", &addr.sin_addr);  // лише loopback, не 0.0.0.0
    if (bind(listener, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(listener, SOMAXCONN) == SOCKET_ERROR) {
        console::err("[server] bind/listen 127.0.0.1:" + std::to_string(port) + ": " +
                     net::wsa_error_text(WSAGetLastError()));
        closesocket(listener);
        return 1;
    }
    g_listener = listener;
    SetConsoleCtrlHandler(on_console_ctrl, TRUE);
    console::out("[server] слухаю 127.0.0.1:" + std::to_string(port) + " (команди консолі: state, quit)");

    // Керування з консолі сервера: state — стан, quit — коректне завершення.
    std::thread([] {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);  // BOM від перенаправленого вводу
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (line == "quit" || line == "exit") {
                request_stop();
                return;
            }
            if (line == "state") print_state();
        }
    }).detach();

    unsigned long conn_no = 0;
    while (!g_stop) {
        SOCKET c = accept(listener, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
            if (g_stop) break;
            console::err("[server] accept: " + net::wsa_error_text(WSAGetLastError()));
            continue;
        }
        DWORD send_timeout_ms = 2000;  // повільний одержувач: запис довше 2 с -> від'єднання
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send_timeout_ms), sizeof(send_timeout_ms));
        BOOL nodelay = TRUE;  // короткі кадри request/reply без затримки Nagle
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

        auto s = std::make_shared<Session>();
        s->sock = c;
        s->conn_no = ++conn_no;
        {
            std::lock_guard<std::mutex> lock(g_state_mu);
            g_sessions.insert(s);
        }
        {
            std::lock_guard<std::mutex> lock(g_threads_mu);
            ++g_threads;
        }
        say("нове з'єднання #" + std::to_string(s->conn_no));
        g_journal.write("-", "-", "ACCEPT", "OK", "#" + std::to_string(s->conn_no));
        std::thread(serve_client, s).detach();
    }

    // Завершення: розірвати з'єднання, дочекатися потоків, завершити помічника.
    console::out("[server] зупинка: закриваю з'єднання");
    {
        std::lock_guard<std::mutex> lock(g_state_mu);
        for (const auto& s : g_sessions) {
            std::lock_guard<std::mutex> wl(s->write_mu);
            if (!s->closed) shutdown(s->sock, SD_BOTH);
        }
    }
    {
        std::unique_lock<std::mutex> lock(g_threads_mu);
        g_threads_cv.wait_for(lock, std::chrono::seconds(5), [] { return g_threads == 0; });
    }
    helper.stop();
    g_journal.write("-", "-", "STOP", "OK");
    console::out("[server] завершено");
    // Потік консолі може бути заблокований у читанні stdin і тримати блокування потоку CRT;
    // звичайний exit() чекав би на нього, тому дані вже скинуто (fflush), а процес завершується одразу.
    std::fflush(nullptr);
    std::_Exit(0);
}
