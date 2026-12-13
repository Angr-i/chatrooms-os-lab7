// Постійне клієнтське з'єднання з ChatServer: потік-читач розділяє відповіді (RES за request_id) і події (EVT).
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../common/journal.hpp"
#include "../common/net.hpp"

class Connection {
public:
    enum class Status { Ok, Err, Timeout, Closed, Local };
    struct Reply {
        Status status = Status::Local;
        std::vector<std::string> fields;  // RES;id;OK|ERR;...
        std::string line;
        std::string code() const { return fields.size() > 3 ? fields[3] : ""; }
    };

    Connection(std::string id, bool echo, journal::Journal* j) : id_(std::move(id)), echo_(echo), journal_(j) {}
    ~Connection();

    bool connect(int port, int retry_ms);
    // Надіслати REQ;<auto id>;<client>;<op>;<args> і дочекатися RES з тим самим id (не довше timeout_ms).
    Reply request(const std::string& op, const std::vector<std::string>& args, int timeout_ms);
    // Надіслати довільний рядок як є (для перевірки валідації сервером).
    // expect_rid — id очікуваної відповіді; порожній — взяти з другого поля рядка (або 0).
    Reply raw(const std::string& line, int timeout_ms, const std::string& expect_rid = "");
    // Дочекатися події, що містить substr (подія вилучається з черги).
    bool wait_event(const std::string& substr, int timeout_ms, std::string* got = nullptr);
    // Перевірити, що такої події не надійшло протягом ms.
    bool no_event(const std::string& substr, int ms);
    bool wait_closed(int timeout_ms);
    bool closed();
    void close();  // закрити сокет без QUIT
    const std::string& id() const { return id_; }

private:
    void reader_loop();
    Reply send_and_wait(const std::string& line, const std::string& rid, int timeout_ms);
    void print(const std::string& s);

    std::string id_;
    bool echo_;
    journal::Journal* journal_;
    SOCKET sock_ = INVALID_SOCKET;
    std::thread reader_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::map<std::string, std::string> responses_;
    std::deque<std::string> events_;
    bool closed_ = false;
    std::atomic<bool> closing_{false};  // close() викликав сам клієнт
    long next_id_ = 1;
};
