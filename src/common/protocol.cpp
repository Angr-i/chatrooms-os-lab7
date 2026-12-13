#include "protocol.hpp"

#include <algorithm>

namespace proto {

std::vector<std::string> split(const std::string& s, char delim) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == delim) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

std::string join(const std::vector<std::string>& parts, char delim) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i) out.push_back(delim);
        out += parts[i];
    }
    return out;
}

bool is_positive_int(const std::string& s) {
    if (s.empty() || s.size() > 9) return false;
    if (!std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    return s != std::string(s.size(), '0');
}

bool is_valid_client_id(const std::string& s) {
    if (s == "A" || s == "B" || s == "C") return true;
    if (s.size() < 2 || s[0] != 'L') return false;
    const std::string num = s.substr(1);
    if (!is_positive_int(num) || num[0] == '0') return false;
    const int n = std::stoi(num);
    return n >= 1 && n <= 10;
}

bool is_valid_token(const std::string& s) {
    if (s.empty() || s.size() > kMaxToken) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
               c == '-';
    });
}

std::size_t utf8_length(const std::string& s) {
    std::size_t n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80) ++n;  // рахуємо лише перші байти символів
    return n;
}

bool is_valid_text(const std::string& s) {
    // до 80 символів і не більше 160 байтів: тоді історія з 20 повідомлень гарантовано вміщується у 4096 байтів
    if (s.empty() || utf8_length(s) > kMaxText || s.size() > 2 * kMaxText) return false;
    for (unsigned char c : s) {
        if (c == ';' || c == ',' || c == '|' || c == '\r' || c == '\n') return false;
        if (c < 0x20 && c != '\t') return false;
    }
    return true;
}

const std::vector<std::string>& rooms() {
    static const std::vector<std::string> r{"study", "dev"};
    return r;
}

bool is_known_room(const std::string& s) {
    const auto& r = rooms();
    return std::find(r.begin(), r.end(), s) != r.end();
}

LineBuffer::Result LineBuffer::next(std::string& line) {
    const std::size_t pos = buf_.find('\n');
    if (pos == std::string::npos) {
        // max_line_ враховує LF, тож без LF допустимо щонайбільше max_line_ - 1 байт
        return buf_.size() >= max_line_ ? Result::TooLong : Result::NeedMore;
    }
    if (pos + 1 > max_line_) return Result::TooLong;
    line.assign(buf_, 0, pos);
    buf_.erase(0, pos + 1);
    if (!line.empty() && line.back() == '\r') line.pop_back();  // CRLF -> LF
    return Result::Line;
}

}  // namespace proto
