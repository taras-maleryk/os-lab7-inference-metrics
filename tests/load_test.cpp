#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
constexpr int kRequestsPerClient = 50;
constexpr auto kReplyTimeout = std::chrono::seconds(10);

struct Connection {
    SOCKET socket = INVALID_SOCKET;
    std::string id;
    long long next_request_id = 0;
    std::string receive_buffer;

    ~Connection() {
        if (socket != INVALID_SOCKET) closesocket(socket);
    }

    bool connect_to(unsigned short port, const std::string& client_id) {
        id = client_id;
        socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (socket == INVALID_SOCKET) return false;

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        if (inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1) return false;
        if (connect(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) return false;

        std::string reply;
        return request("HELLO", {}, reply) && reply == "RES;1;OK;CONNECTED";
    }

    bool read_line(std::string& line) {
        const auto deadline = Clock::now() + kReplyTimeout;
        for (;;) {
            const auto newline = receive_buffer.find('\n');
            if (newline != std::string::npos) {
                line = receive_buffer.substr(0, newline);
                receive_buffer.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                return true;
            }
            if (receive_buffer.size() > 4096 || Clock::now() >= deadline) return false;

            fd_set reads;
            FD_ZERO(&reads);
            FD_SET(socket, &reads);
            const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - Clock::now());
            timeval timeout{};
            timeout.tv_sec = static_cast<long>(remaining.count() / 1000000);
            timeout.tv_usec = static_cast<long>(remaining.count() % 1000000);
            const int ready = select(0, &reads, nullptr, nullptr, &timeout);
            if (ready <= 0) return false;

            char chunk[1024];
            const int received = recv(socket, chunk, sizeof(chunk), 0);
            if (received <= 0) return false;
            receive_buffer.append(chunk, static_cast<size_t>(received));
        }
    }

    bool request(const std::string& operation, const std::vector<std::string>& args,
        std::string& reply, double* rtt_ms = nullptr) {
        const long long request_id = ++next_request_id;
        std::string frame = "REQ;" + std::to_string(request_id) + ";" + id + ";" + operation;
        for (const auto& arg : args) frame += ";" + arg;
        frame.push_back('\n');

        const auto started = Clock::now();
        size_t sent = 0;
        while (sent < frame.size()) {
            const int count = send(socket, frame.data() + sent,
                static_cast<int>(frame.size() - sent), 0);
            if (count <= 0) return false;
            sent += static_cast<size_t>(count);
        }
        if (!read_line(reply)) return false;
        const auto finished = Clock::now();

        const std::string prefix = "RES;" + std::to_string(request_id) + ";";
        if (reply.compare(0, prefix.size(), prefix) != 0) return false;
        if (rtt_ms) *rtt_ms = std::chrono::duration<double, std::milli>(finished - started).count();
        return true;
    }
};

struct WsaGuard {
    ~WsaGuard() { WSACleanup(); }
};

struct Metrics {
    unsigned long long pid = 0;
    unsigned long long cpu_ms = 0;
    unsigned long long ram_kb = 0;
};

bool parse_metric(const std::string& reply, Metrics& metrics) {
    const std::string prefix = "RES;";
    if (reply.compare(0, prefix.size(), prefix) != 0 || reply.find(";OK;") == std::string::npos) return false;
    const auto read_value = [&](const std::string& key, unsigned long long& value) {
        const auto begin = reply.find(key);
        if (begin == std::string::npos) return false;
        const auto start = begin + key.size();
        const auto end = reply.find(';', start);
        try {
            size_t consumed = 0;
            value = std::stoull(reply.substr(start, end == std::string::npos ? end : end - start), &consumed);
            return consumed > 0;
        } catch (...) {
            return false;
        }
    };
    return read_value("pid=", metrics.pid) &&
        read_value("cpu_ms=", metrics.cpu_ms) &&
        read_value("ram_kb=", metrics.ram_kb);
}

struct WorkerResult {
    unsigned long long successes = 0;
    unsigned long long errors = 0;
    unsigned long long attempted = 0;
    double rtt_sum_ms = 0.0;
    bool transport_ok = true;
};

bool get_metrics(Connection& connection, Metrics& metrics) {
    std::string reply;
    return connection.request("METRICS", {}, reply) && parse_metric(reply, metrics);
}

void write_csv(unsigned int clients, unsigned long long successes, unsigned long long errors,
    unsigned long long attempted, double seconds, double average_rtt, double throughput,
    unsigned long long cpu_delta, unsigned long long ram_kb, unsigned long long server_pid) {
    const char* path = "load_test_results.csv";
    std::ifstream existing(path);
    const bool has_header = existing.good();
    existing.close();

    std::ofstream output(path, std::ios::app);
    if (!has_header) {
        output << "timestamp,clients,success,error,attempted,time_s,mean_rtt_ms,throughput_sps,cpu_delta_ms,ram_kb,server_pid\n";
    }

    SYSTEMTIME now{};
    GetLocalTime(&now);
    output << std::setfill('0') << std::setw(4) << now.wYear << '-'
        << std::setw(2) << now.wMonth << '-' << std::setw(2) << now.wDay << ' '
        << std::setw(2) << now.wHour << ':' << std::setw(2) << now.wMinute << ':'
        << std::setw(2) << now.wSecond << '.' << std::setw(3) << now.wMilliseconds
        << ',' << clients << ',' << successes << ',' << errors << ',' << attempted << ','
        << std::fixed << std::setprecision(6) << seconds << ','
        << std::setprecision(3) << average_rtt << ',' << throughput << ','
        << cpu_delta << ',' << ram_kb << ',' << server_pid << '\n';
}
} // namespace

int main(int argc, char** argv) {
    unsigned int port = 50707;
    unsigned int clients = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if ((arg == "--port" || arg == "--clients") && i + 1 < argc) {
            const std::string value = argv[++i];
            try {
                size_t consumed = 0;
                const auto parsed = std::stoul(value, &consumed);
                if (consumed != value.size()) return 1;
                if (arg == "--port") port = static_cast<unsigned int>(parsed);
                else clients = static_cast<unsigned int>(parsed);
            } catch (...) {
                return 1;
            }
        } else {
            std::cerr << "Usage: load_test.exe --port 50707 --clients 1|5|10\n";
            return 1;
        }
    }
    if (port < 1 || port > 65535 || (clients != 1 && clients != 5 && clients != 10)) {
        std::cerr << "clients must be 1, 5, or 10; port must be 1..65535\n";
        return 1;
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed\n";
        return 2;
    }
    WsaGuard wsa_guard;

    std::vector<Connection> connections(clients);
    for (unsigned int i = 0; i < clients; ++i) {
        const std::string id = "L" + std::to_string(i + 1);
        if (!connections[i].connect_to(static_cast<unsigned short>(port), id)) {
            std::cerr << "HELLO/connect failed for " << id << '\n';
            return 3;
        }
    }

    Metrics before{};
    if (!get_metrics(connections[0], before) || before.ram_kb == 0) {
        std::cerr << "Could not read starting METRICS\n";
        return 4;
    }

    std::vector<WorkerResult> results(clients);
    std::atomic<unsigned int> ready{0};
    std::atomic<bool> begin{false};
    std::vector<std::thread> workers;
    workers.reserve(clients);

    for (unsigned int i = 0; i < clients; ++i) {
        workers.emplace_back([&, i]() {
            ready.fetch_add(1, std::memory_order_release);
            while (!begin.load(std::memory_order_acquire)) std::this_thread::yield();

            auto& connection = connections[i];
            auto& result = results[i];
            for (int request_number = 1; request_number <= kRequestsPerClient; ++request_number) {
                const std::string token = "N" + std::to_string(clients) + "_C" +
                    std::to_string(i + 1) + "_R" + std::to_string(request_number);
                std::string reply;
                double rtt = 0.0;
                ++result.attempted;
                if (!connection.request("PROBE", {token}, reply, &rtt)) {
                    ++result.errors;
                    result.transport_ok = false;
                    break;
                }
                const std::string expected = ";OK;" + token;
                if (reply.find(expected) == std::string::npos) {
                    ++result.errors;
                } else {
                    ++result.successes;
                    result.rtt_sum_ms += rtt;
                }
            }
        });
    }

    while (ready.load(std::memory_order_acquire) != clients) std::this_thread::yield();
    const auto started = Clock::now();
    begin.store(true, std::memory_order_release);
    for (auto& worker : workers) worker.join();
    const auto finished = Clock::now();

    Metrics after{};
    if (!get_metrics(connections[0], after) || after.pid != before.pid || after.ram_kb == 0 ||
        after.cpu_ms < before.cpu_ms) {
        std::cerr << "Could not read ending METRICS\n";
        return 5;
    }

    unsigned long long successes = 0, errors = 0, attempted = 0;
    double rtt_sum = 0.0;
    bool transport_ok = true;
    for (const auto& result : results) {
        successes += result.successes;
        errors += result.errors;
        attempted += result.attempted;
        rtt_sum += result.rtt_sum_ms;
        transport_ok = transport_ok && result.transport_ok;
    }

    const double seconds = std::chrono::duration<double>(finished - started).count();
    const double average_rtt = successes ? rtt_sum / static_cast<double>(successes) : 0.0;
    const double throughput = seconds > 0.0 ? static_cast<double>(successes) / seconds : 0.0;
    const unsigned long long cpu_delta = after.cpu_ms - before.cpu_ms;

    write_csv(clients, successes, errors, attempted, seconds, average_rtt, throughput,
        cpu_delta, after.ram_kb, after.pid);

    std::cout << std::fixed << std::setprecision(3)
        << "N=" << clients
        << " S=" << successes
        << " E=" << errors
        << " attempted=" << attempted
        << " T_s=" << seconds
        << " mean_RTT_ms=" << average_rtt
        << " S_per_s=" << throughput
        << " delta_CPU_ms=" << cpu_delta
        << " RAM_kb=" << after.ram_kb
        << " server_PID=" << after.pid << '\n';

    std::string quit_reply;
    for (auto& connection : connections) connection.request("QUIT", {}, quit_reply);
    return (successes == static_cast<unsigned long long>(clients * kRequestsPerClient) &&
        errors == 0 && transport_ok) ? 0 : 6;
}

