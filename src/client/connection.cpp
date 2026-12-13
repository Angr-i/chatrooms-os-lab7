#include "connection.hpp"

#include <chrono>

#include "../common/console.hpp"
#include "../common/protocol.hpp"

Connection::~Connection() {
    close();
    if (reader_.joinable()) reader_.join();
}

void Connection::print(const std::string& s) {
    if (echo_) console::out("[" + id_ + "] " + s);
}

bool Connection::connect(int port, int retry_ms) {
    sock_ = net::connect_loopback(port, retry_ms);
    if (sock_ == INVALID_SOCKET) {
        console::err("[" + id_ + "] connect 127.0.0.1:" + std::to_string(port) + ": " +
                     net::wsa_error_text(WSAGetLastError()));
        return false;
    }
    BOOL nodelay = TRUE;
    setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    reader_ = std::thread(&Connection::reader_loop, this);
    return true;
}

// Окремий потік читає сокет постійно, тому події з'являються без введення команди.
void Connection::reader_loop() {
    net::SocketReader reader(sock_, proto::kMaxResponse);
    for (;;) {
        std::string line;
        const auto st = reader.read_line(line);
        if (st != net::ReadStatus::Line) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                closed_ = true;
            }
            cv_.notify_all();
            if (closing_) return;  // сокет закрив сам клієнт
            print(std::string("з'єднання закрито (") + net::to_string(st) + ")");
            if (journal_) journal_->write(id_, "-", "DISCONNECT", net::to_string(st));
            return;
        }
        const auto f = proto::split(line, ';');
        if (f[0] == "EVT") {
            print("<- " + line);
            if (journal_) journal_->write(id_, "EVT", f.size() > 1 ? f[1] : "?", "RECEIVED", f.size() > 3 ? f[3] : "");
            std::lock_guard<std::mutex> lock(mu_);
            events_.push_back(line);
        } else if (f[0] == "RES" && f.size() >= 3) {
            print("<- " + line);
            std::lock_guard<std::mutex> lock(mu_);
            responses_[f[1]] = line;
        } else {
            print("<- (невідомий кадр) " + line);
            continue;
        }
        cv_.notify_all();
    }
}

Connection::Reply Connection::send_and_wait(const std::string& line, const std::string& rid, int timeout_ms) {
    Reply r;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) {
            r.status = Status::Closed;
            return r;
        }
    }
    print("-> " + line);
    if (!net::send_line(sock_, line + "\n")) {
        r.status = Status::Closed;
        print("помилка send: " + net::wsa_error_text(WSAGetLastError()));
        return r;
    }
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return responses_.count(rid) || closed_; });
    auto it = responses_.find(rid);
    if (it == responses_.end()) {
        r.status = closed_ ? Status::Closed : Status::Timeout;
        lock.unlock();
        // Після тайм-ауту результат невідомий: запит не повторюємо автоматично.
        print(r.status == Status::Timeout ? "немає відповіді за " + std::to_string(timeout_ms) + " мс — результат невідомий"
                                          : "з'єднання закрито до відповіді — результат невідомий");
        return r;
    }
    r.line = it->second;
    responses_.erase(it);
    lock.unlock();
    r.fields = proto::split(r.line, ';');
    r.status = (r.fields.size() > 2 && r.fields[2] == "OK") ? Status::Ok : Status::Err;
    return r;
}

Connection::Reply Connection::request(const std::string& op, const std::vector<std::string>& args, int timeout_ms) {
    std::string rid;
    {
        std::lock_guard<std::mutex> lock(mu_);
        rid = std::to_string(next_id_++);
    }
    std::vector<std::string> parts{"REQ", rid, id_, op};
    parts.insert(parts.end(), args.begin(), args.end());
    const std::string line = proto::join(parts, ';');
    if (line.size() + 1 > proto::kMaxRequest) {
        print("запит довший за 512 байтів — не надіслано");
        return Reply{};
    }
    Reply r = send_and_wait(line, rid, timeout_ms);
    if (journal_) journal_->write(id_, rid, op, r.status == Status::Ok ? "OK" : (r.status == Status::Err ? "ERR_" + r.code() : "NO_REPLY"),
                                  args.empty() ? "" : args[0]);
    return r;
}

Connection::Reply Connection::raw(const std::string& line, int timeout_ms, const std::string& expect_rid) {
    const auto f = proto::split(line, ';');
    std::string rid = (f.size() > 1 && proto::is_positive_int(f[1])) ? f[1] : "0";
    if (!expect_rid.empty()) rid = expect_rid;
    return send_and_wait(line, rid, timeout_ms);
}

bool Connection::wait_event(const std::string& substr, int timeout_ms, std::string* got) {
    std::unique_lock<std::mutex> lock(mu_);
    auto find = [&] {
        for (auto it = events_.begin(); it != events_.end(); ++it)
            if (it->find(substr) != std::string::npos) {
                if (got) *got = *it;
                events_.erase(it);
                return true;
            }
        return false;
    };
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), find);
}

bool Connection::no_event(const std::string& substr, int ms) { return !wait_event(substr, ms); }

bool Connection::wait_closed(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return closed_; });
}

bool Connection::closed() {
    std::lock_guard<std::mutex> lock(mu_);
    return closed_;
}

void Connection::close() {
    if (sock_ != INVALID_SOCKET) {
        closing_ = true;
        shutdown(sock_, SD_BOTH);
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
}
