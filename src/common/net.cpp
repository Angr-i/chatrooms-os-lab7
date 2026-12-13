#include "net.hpp"

#include <chrono>
#include <thread>

namespace net {

WsaGuard::WsaGuard() {
    WSADATA wsa{};
    rc_ = WSAStartup(MAKEWORD(2, 2), &wsa);  // повертає код помилки безпосередньо
}

WsaGuard::~WsaGuard() {
    if (rc_ == 0) WSACleanup();
}

bool send_all(SOCKET s, const char* data, int len) {
    while (len > 0) {
        const int n = send(s, data, len, 0);
        if (n == SOCKET_ERROR || n == 0) return false;  // SO_SNDTIMEO або розрив
        data += n;
        len -= n;
    }
    return true;
}

SOCKET make_tcp_socket() {
    // WSA_FLAG_NO_HANDLE_INHERIT: сокет не потрапить у дочірній процес (аналог SOCK_CLOEXEC).
    // WSA_FLAG_OVERLAPPED (як у звичайного socket()): без нього синхронні операції над сокетом
    // серіалізуються, і заблокований recv потоку-читача не дасть іншому потоку виконати send.
    return WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
}

SOCKET connect_loopback(int port, int retry_ms) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    if (InetPtonA(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) return INVALID_SOCKET;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(retry_ms);
    for (;;) {
        SOCKET s = make_tcp_socket();
        if (s == INVALID_SOCKET) return INVALID_SOCKET;
        if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) return s;
        const int err = WSAGetLastError();
        closesocket(s);
        if (std::chrono::steady_clock::now() >= deadline) {
            WSASetLastError(err);
            return INVALID_SOCKET;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // очікування старту сервера
    }
}

const char* to_string(ReadStatus st) {
    switch (st) {
        case ReadStatus::Line: return "LINE";
        case ReadStatus::Eof: return "EOF";
        case ReadStatus::Error: return "ERROR";
        case ReadStatus::Timeout: return "TIMEOUT";
        case ReadStatus::TooLong: return "TOO_LONG";
    }
    return "?";
}

ReadStatus SocketReader::read_line(std::string& line, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
    for (;;) {
        switch (buf_.next(line)) {
            case proto::LineBuffer::Result::Line: return ReadStatus::Line;
            case proto::LineBuffer::Result::TooLong: return ReadStatus::TooLong;
            case proto::LineBuffer::Result::NeedMore: break;
        }
        if (timeout_ms >= 0) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return ReadStatus::Timeout;
            WSAPOLLFD p{};
            p.fd = s_;
            p.events = POLLRDNORM;
            const int rc = WSAPoll(&p, 1, static_cast<INT>(left));
            if (rc == SOCKET_ERROR) {
                last_error_ = WSAGetLastError();
                return ReadStatus::Error;
            }
            if (rc == 0) return ReadStatus::Timeout;
        }
        char tmp[2048];
        const int n = recv(s_, tmp, sizeof(tmp), 0);
        if (n == 0) return ReadStatus::Eof;  // peer коректно завершив потік
        if (n == SOCKET_ERROR) {
            last_error_ = WSAGetLastError();
            return ReadStatus::Error;
        }
        buf_.append(tmp, static_cast<std::size_t>(n));
    }
}

std::string wsa_error_text(int code) {
    char* msg = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   static_cast<DWORD>(code), MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), reinterpret_cast<LPSTR>(&msg), 0,
                   nullptr);
    std::string text = "WSA " + std::to_string(code);
    if (msg) {
        std::string m(msg);
        while (!m.empty() && (m.back() == '\n' || m.back() == '\r' || m.back() == '.')) m.pop_back();
        text += " (" + m + ")";
        LocalFree(msg);
    }
    return text;
}

}  // namespace net
