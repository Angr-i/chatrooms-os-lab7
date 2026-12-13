// Дослід продуктивності (розділ 14 методички).
// N окремих TCP-з'єднань L1..LN у потоках одного тестового процесу. Відлік часу починається після
// підключення всіх клієнтів; кожен надсилає count PROBE з різними token, наступний — після відповіді.
// RTT вимірюється монотонним годинником steady_clock і не включає HELLO/QUIT.
// CPU і Working Set сервера фіксуються запитом SRVSTAT на початку і в кінці серії (до відключення).
#include "bench.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include "../common/console.hpp"
#include "../common/net.hpp"
#include "../common/protocol.hpp"

namespace {

using Clock = std::chrono::steady_clock;

struct Worker {
    std::string id;
    SOCKET sock = INVALID_SOCKET;
    std::unique_ptr<net::SocketReader> reader;
    long next_rid = 1;
    int ok = 0, errors = 0;
    std::vector<double> rtt_ms;
    bool connected = false;
};

// Синхронний обмін: один запит — одна відповідь (подій у цьому режимі немає).
bool exchange(Worker& w, const std::string& op, const std::string& arg, std::vector<std::string>& reply) {
    const std::string rid = std::to_string(w.next_rid++);
    std::string line = "REQ;" + rid + ";" + w.id + ";" + op + (arg.empty() ? "" : ";" + arg) + "\n";
    if (!net::send_line(w.sock, line)) return false;
    std::string got;
    if (w.reader->read_line(got, proto::kReplyTimeoutMs) != net::ReadStatus::Line) return false;
    reply = proto::split(got, ';');
    return reply.size() >= 3 && reply[0] == "RES" && reply[1] == rid && reply[2] == "OK";
}

// Простий бар'єр (std::latch з'явився лише в C++20).
class Gate {
public:
    void arrive() {
        std::lock_guard<std::mutex> l(mu_);
        ++arrived_;
        cv_.notify_all();
    }
    void wait_all(int n) {
        std::unique_lock<std::mutex> l(mu_);
        cv_.wait(l, [&] { return arrived_ >= n; });
    }
    void open() {
        std::lock_guard<std::mutex> l(mu_);
        open_ = true;
        cv_.notify_all();
    }
    void wait_open() {
        std::unique_lock<std::mutex> l(mu_);
        cv_.wait(l, [&] { return open_; });
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    int arrived_ = 0;
    bool open_ = false;
};

}  // namespace

int run_bench(int port, int n, int count, const std::string& out_csv, int retry_ms) {
    if (n < 1 || n > 10 || count < 1) {
        console::err("bench: N має бути 1..10 (ідентифікатори L1..L10), count >= 1");
        return 2;
    }
    std::vector<Worker> workers(static_cast<std::size_t>(n));
    Gate ready, start, done, release;

    // Підключення та HELLO — до початку відліку часу.
    for (int i = 0; i < n; ++i) {
        Worker& w = workers[i];
        w.id = "L" + std::to_string(i + 1);
        w.sock = net::connect_loopback(port, retry_ms);
        if (w.sock == INVALID_SOCKET) {
            console::err("bench: connect " + w.id + ": " + net::wsa_error_text(WSAGetLastError()));
            return 4;
        }
        BOOL nodelay = TRUE;
        setsockopt(w.sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        w.reader = std::make_unique<net::SocketReader>(w.sock, proto::kMaxResponse);
        std::vector<std::string> rep;
        if (!exchange(w, "HELLO", "", rep)) {
            console::err("bench: HELLO " + w.id + " відхилено");
            return 3;
        }
        w.connected = true;
    }

    std::vector<std::thread> threads;
    for (int i = 0; i < n; ++i) {
        threads.emplace_back([&, i] {
            Worker& w = workers[i];
            ready.arrive();
            start.wait_open();
            for (int k = 1; k <= count; ++k) {
                const std::string token = w.id + "_" + std::to_string(k);
                std::vector<std::string> rep;
                const auto t0 = Clock::now();
                const bool ok = exchange(w, "PROBE", token, rep) && rep.size() >= 4 && rep[3] == token;
                const auto t1 = Clock::now();
                if (ok) {
                    ++w.ok;
                    w.rtt_ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
                } else {
                    ++w.errors;  // помилка або тайм-аут
                }
            }
            done.arrive();
            release.wait_open();  // з'єднання лишаються відкритими до заміру CPU/RAM
        });
    }

    ready.wait_all(n);
    std::vector<std::string> st0, st1;
    exchange(workers[0], "SRVSTAT", "", st0);  // L1 чекає біля бар'єра, тож з'єднання вільне
    const auto t_begin = Clock::now();
    start.open();
    done.wait_all(n);
    const auto t_end = Clock::now();
    exchange(workers[0], "SRVSTAT", "", st1);
    release.open();
    for (auto& t : threads) t.join();

    // QUIT і закриття з'єднань (не входить у вимірювання).
    for (auto& w : workers) {
        std::vector<std::string> rep;
        exchange(w, "QUIT", "", rep);
        closesocket(w.sock);
    }

    int s_ok = 0, s_err = 0;
    std::vector<double> all;
    for (auto& w : workers) {
        s_ok += w.ok;
        s_err += w.errors;
        all.insert(all.end(), w.rtt_ms.begin(), w.rtt_ms.end());
    }
    const double t_s = std::chrono::duration<double>(t_end - t_begin).count();
    double avg = 0, mn = 0, mx = 0;
    if (!all.empty()) {
        for (double x : all) avg += x;
        avg /= static_cast<double>(all.size());
        mn = *std::min_element(all.begin(), all.end());
        mx = *std::max_element(all.begin(), all.end());
    }
    const double thr = t_s > 0 ? s_ok / t_s : 0;
    double cpu_ms = -1, cpu_pct = -1, mcycles = -1;
    long long ws_kb = -1;
    if (st0.size() >= 6 && st1.size() >= 6) {
        cpu_ms = std::atof(st1[3].c_str()) - std::atof(st0[3].c_str());  // GetProcessTimes, user + kernel
        cpu_pct = t_s > 0 ? 100.0 * cpu_ms / (t_s * 1000.0) : 0;
        ws_kb = std::atoll(st1[4].c_str());
        mcycles = (std::stod(st1[5]) - std::stod(st0[5])) / 1e6;  // QueryProcessCycleTime
    }

    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "N=%d  S/E=%d/%d (очікувано %d)  T=%.3f с  RTT сер.=%.3f мс (мін %.3f, макс %.3f)  S/T=%.1f зап./с  "
                  "CPU сервера=%.1f мс (%.1f%%), %.2f млн тактів  RAM сервера=%lld КБ",
                  n, s_ok, s_err, n * count, t_s, avg, mn, mx, thr, cpu_ms, cpu_pct, mcycles, ws_kb);
    console::out(buf);

    if (!out_csv.empty()) {
        std::error_code ec;
        const auto parent = std::filesystem::path(out_csv).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
        const bool fresh = !std::filesystem::exists(out_csv);
        std::ofstream f(out_csv, std::ios::app);
        if (fresh) f << "N,S,E,T_s,rtt_avg_ms,rtt_min_ms,rtt_max_ms,throughput_rps,cpu_ms,cpu_pct,cpu_mcycles,ram_kb\n";
        std::snprintf(buf, sizeof(buf), "%d,%d,%d,%.4f,%.3f,%.3f,%.3f,%.1f,%.1f,%.1f,%.2f,%lld\n", n, s_ok, s_err, t_s,
                      avg, mn, mx, thr, cpu_ms, cpu_pct, mcycles, ws_kb);
        f << buf;
    }
    return (s_ok + s_err == n * count) ? 0 : 1;
}
