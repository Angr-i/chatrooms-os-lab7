// Спільні правила текстового протоколу ChatRooms: розбір полів, валідація, виділення рядків із потоку байтів.
#pragma once
#include <cstddef>
#include <string>
#include <vector>

namespace proto {

constexpr std::size_t kMaxRequest = 512;    // запит клієнта, включно з LF
constexpr std::size_t kMaxResponse = 4096;  // відповідь або подія, включно з LF
constexpr std::size_t kMaxText = 80;        // текст повідомлення, у символах UTF-8
constexpr std::size_t kMaxList = 20;        // учасників у кімнаті / повідомлень історії в кімнаті
constexpr std::size_t kMaxToken = 32;       // msg_id, token PROBE
constexpr int kDefaultPort = 50707;
constexpr int kReplyTimeoutMs = 10000;      // очікування відповіді на запит (PROBE та інші)

std::vector<std::string> split(const std::string& s, char delim);
std::string join(const std::vector<std::string>& parts, char delim);

bool is_positive_int(const std::string& s);
bool is_valid_client_id(const std::string& s);  // A, B, C, L1..L10
bool is_valid_token(const std::string& s);      // [A-Za-z0-9_-]{1,32}
bool is_valid_text(const std::string& s);       // 1..80 символів, без ; , | CR LF
bool is_known_room(const std::string& s);       // study, dev
std::size_t utf8_length(const std::string& s);
const std::vector<std::string>& rooms();

// Накопичує байти з потоку (TCP або pipe) і виділяє завершені рядки за LF.
// Один read/recv не дорівнює одному повідомленню: дані можуть прийти частинами або разом.
class LineBuffer {
public:
    explicit LineBuffer(std::size_t max_line) : max_line_(max_line) {}
    void append(const char* data, std::size_t n) { buf_.append(data, n); }
    enum class Result { Line, NeedMore, TooLong };
    // Line: у line завершений рядок без LF (і без CR перед LF).
    // TooLong: рядок без LF перевищив межу — кадр некоректний.
    Result next(std::string& line);

private:
    std::size_t max_line_;
    std::string buf_;
};

}  // namespace proto
