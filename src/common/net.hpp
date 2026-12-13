// Обгортки Winsock: ініціалізація, повна передача кадру, читання рядків із сокета з тайм-аутом.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <string>

#include "protocol.hpp"

namespace net {

// Кожному вдалому WSAStartup відповідає WSACleanup (RAII).
class WsaGuard {
public:
    WsaGuard();
    ~WsaGuard();
    bool ok() const { return rc_ == 0; }
    int error() const { return rc_; }

private:
    int rc_;
};

// Передати всі байти: send може записати лише частину буфера.
bool send_all(SOCKET s, const char* data, int len);
inline bool send_line(SOCKET s, const std::string& line_with_lf) {
    return send_all(s, line_with_lf.data(), static_cast<int>(line_with_lf.size()));
}

// Створити TCP-сокет, який не успадковується дочірніми процесами.
SOCKET make_tcp_socket();
// Під'єднатися до 127.0.0.1:port; retry_ms > 0 — повторювати спроби, поки сервер не почне слухати.
SOCKET connect_loopback(int port, int retry_ms);

enum class ReadStatus { Line, Eof, Error, Timeout, TooLong };
const char* to_string(ReadStatus st);

// Читач рядків із сокета: накопичує фрагменти recv у LineBuffer.
class SocketReader {
public:
    SocketReader(SOCKET s, std::size_t max_line) : s_(s), buf_(max_line) {}
    // timeout_ms < 0 — чекати без обмеження (неактивний сеанс не є помилкою).
    ReadStatus read_line(std::string& line, int timeout_ms = -1);
    int last_error() const { return last_error_; }

private:
    SOCKET s_;
    proto::LineBuffer buf_;
    int last_error_ = 0;
};

std::string wsa_error_text(int code);

}  // namespace net
