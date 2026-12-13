// HistoryService — допоміжний процес ChatRooms.
// Запускається сервером; stdin і stdout — кінці двох анонімних каналів (CreatePipe), stderr — файл діагностики.
// Зберігає прийняті повідомлення у history.csv і повертає історію кімнати в порядку збереження.
//
// Внутрішній протокол (рядки, завершені LF):
//   -> READY;<pid>                              після старту
//   <- PROBE;<seq>;<token>                      -> ACK;<seq>;<token>
//   <- SAVE;<seq>;<msg_id>;<room>;<client>;<text> -> ACK;<seq>;<номер запису> | NAK;<seq>;<код>
//   <- GET;<seq>;<room>                         -> HIST;<seq>;<msg_id>|<client>|<text>,...
//   <- END                                      -> завершення з кодом 0 (так само при EOF)
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../common/console.hpp"
#include "../common/journal.hpp"
#include "../common/protocol.hpp"

namespace {

struct Entry {
    std::string msg_id, client, text;
};

HANDLE g_in = INVALID_HANDLE_VALUE;
HANDLE g_out = INVALID_HANDLE_VALUE;
std::FILE* g_history = nullptr;
bool g_history_broken = false;
std::map<std::string, std::vector<Entry>> g_rooms;
std::set<std::string> g_ids;
unsigned long g_saved = 0;
journal::Journal g_journal;

void diag(const std::string& s) { console::err("[history " + std::to_string(GetCurrentProcessId()) + "] " + s); }

// Записати весь рядок у канал відповідей: WriteFile може записати частину буфера.
bool write_reply(const std::string& line) {
    const std::string data = line + "\n";
    const char* p = data.data();
    DWORD left = static_cast<DWORD>(data.size());
    while (left > 0) {
        DWORD sent = 0;
        if (!WriteFile(g_out, p, left, &sent, nullptr)) {
            diag("WriteFile у канал відповідей: " + console::win_error_text(GetLastError()));
            return false;
        }
        p += sent;
        left -= sent;
    }
    return true;  // анонімний канал небуферизований на рівні процесу, flush не потрібен
}

bool append_row(const Entry& e, const std::string& room) {
    if (!g_history || g_history_broken) return false;
    const std::string row = std::to_string(g_saved + 1) + "," + e.msg_id + "," + room + "," + e.client + "," + e.text +
                            "," + journal::now_text() + "\n";
    if (std::fputs(row.c_str(), g_history) < 0 || std::fflush(g_history) != 0) {
        g_history_broken = true;
        diag(std::string("помилка запису history.csv: ") + std::strerror(errno));
        return false;
    }
    return true;
}

// Повертає false, якщо треба завершитися.
bool handle(const std::string& line) {
    const auto f = proto::split(line, ';');
    const std::string& cmd = f[0];
    if (cmd == "END") {
        g_journal.write("-", "-", "END", "OK");
        return false;
    }
    const std::string seq = f.size() > 1 ? f[1] : "0";
    if (f.size() < 2 || !proto::is_positive_int(seq)) {
        diag("некоректний рядок: " + line);
        return write_reply("NAK;0;BAD_REQUEST");
    }

    if (cmd == "PROBE" && f.size() == 3) {
        g_journal.write("-", seq, "PROBE", "ACK", f[2]);
        return write_reply("ACK;" + seq + ";" + f[2]);
    }

    if (cmd == "SAVE" && f.size() == 6) {
        Entry e{f[2], f[4], f[5]};
        const std::string& room = f[3];
        std::string code;
        if (!proto::is_valid_token(e.msg_id) || !proto::is_known_room(room) || !proto::is_valid_client_id(e.client) ||
            !proto::is_valid_text(e.text))
            code = "BAD_REQUEST";
        else if (g_ids.count(e.msg_id))
            code = "DUPLICATE";
        else if (g_rooms[room].size() >= proto::kMaxList)
            code = "BUSY";
        else if (!append_row(e, room))  // ACK лише після запису і fflush
            code = "STORAGE_ERROR";
        if (!code.empty()) {
            g_journal.write(e.client, seq, "SAVE", "NAK_" + code, e.msg_id);
            return write_reply("NAK;" + seq + ";" + code);
        }
        g_ids.insert(e.msg_id);
        g_rooms[room].push_back(e);
        ++g_saved;
        g_journal.write(e.client, seq, "SAVE", "ACK", e.msg_id);
        return write_reply("ACK;" + seq + ";" + std::to_string(g_saved));
    }

    if (cmd == "GET" && f.size() == 3) {
        std::vector<std::string> items;
        for (const auto& e : g_rooms[f[2]]) items.push_back(e.msg_id + "|" + e.client + "|" + e.text);
        g_journal.write("-", seq, "GET", "OK", f[2]);
        return write_reply("HIST;" + seq + ";" + proto::join(items, ','));
    }

    diag("невідома команда: " + line);
    g_journal.write("-", seq, cmd, "NAK_BAD_REQUEST");
    return write_reply("NAK;" + seq + ";BAD_REQUEST");
}

}  // namespace

int main(int argc, char** argv) {
    // Ctrl+C у спільній консолі не повинен обірвати збереження: помічник завершується за END або EOF.
    SetConsoleCtrlHandler(nullptr, TRUE);

    std::string data_dir = "data", logs_dir = "logs";
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--data") == 0) data_dir = argv[i + 1];
        else if (std::strcmp(argv[i], "--logs") == 0) logs_dir = argv[i + 1];
    }

    g_in = GetStdHandle(STD_INPUT_HANDLE);
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (g_in == INVALID_HANDLE_VALUE || g_out == INVALID_HANDLE_VALUE || !g_in || !g_out) {
        diag("немає стандартних дескрипторів");
        return 2;
    }
    g_journal.open(logs_dir, "history");

    std::error_code ec;
    std::filesystem::create_directories(data_dir, ec);
    const std::string path = data_dir + "/history.csv";
    g_history = std::fopen(path.c_str(), "wN");  // новий файл для кожного запуску служби
    if (!g_history) {
        diag("не вдалося створити " + path + ": " + std::strerror(errno));
        g_history_broken = true;
    } else {
        std::fputs("seq,msg_id,room,client,text,time\n", g_history);
        std::fflush(g_history);
    }

    diag("запущено, history=" + path);
    g_journal.write("-", "-", "START", "OK", path);
    if (!write_reply("READY;" + std::to_string(GetCurrentProcessId()))) return 3;

    proto::LineBuffer buf(1024);
    char tmp[1024];
    bool running = true;
    while (running) {
        std::string line;
        auto r = buf.next(line);
        if (r == proto::LineBuffer::Result::Line) {
            running = handle(line);
            continue;
        }
        if (r == proto::LineBuffer::Result::TooLong) {
            diag("надто довгий рядок у каналі команд");
            break;
        }
        DWORD got = 0;
        if (!ReadFile(g_in, tmp, sizeof(tmp), &got, nullptr) || got == 0) {
            const DWORD e = GetLastError();
            diag(e == ERROR_BROKEN_PIPE ? "EOF: сервер закрив канал команд" : "ReadFile: " + console::win_error_text(e));
            g_journal.write("-", "-", "EOF", "OK");
            break;
        }
        buf.append(tmp, got);
    }

    if (g_history) std::fclose(g_history);
    diag("завершення, збережено повідомлень: " + std::to_string(g_saved));
    g_journal.write("-", "-", "EXIT", "OK", std::to_string(g_saved));
    return 0;
}
