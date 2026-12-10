// MetricsServer - Vsevolod Melekhin, PZ-23. Protocol: README.md.
// AI assistance: OpenAI Codex; verified by native MSVC builds and local runs.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
HANDLE g_stop = nullptr;

BOOL WINAPI console_control(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        SetEvent(g_stop);
        return TRUE;
    }
    return FALSE;
}

bool stopping() { return WaitForSingleObject(g_stop, 0) == WAIT_OBJECT_0; }

struct Session {
    explicit Session(SOCKET value) : socket(value) {}
    SOCKET socket; // Only the client thread closes it, under write_mutex.
    std::timed_mutex write_mutex;
    std::atomic<bool> closing{false};
    std::atomic<bool> done{false};
    std::string id; // Protected by g_clients_mutex.
    unsigned subscriptions = 0; // Bit 0: M1; bit 1: M2; same mutex as id.
    std::unordered_set<long long> request_ids; // Client thread only.
};

std::mutex g_clients_mutex;
std::vector<std::shared_ptr<Session>> g_clients;
std::mutex g_journal_mutex;
std::ofstream g_journal;

std::string csv(const std::string& field) {
    std::string value = "\"";
    for (char c : field) { if (c == '"') value += '"'; value += c; }
    return value + '"';
}

void journal(const std::string& client, const std::string& request, const std::string& operation,
    const std::string& result, const std::string& object = "-") {
    std::lock_guard<std::mutex> lock(g_journal_mutex);
    SYSTEMTIME time{};
    GetLocalTime(&time); // Same local millisecond timestamp as Aggregator.
    g_journal << std::setfill('0') << std::setw(4) << time.wYear << '-'
        << std::setw(2) << time.wMonth << '-' << std::setw(2) << time.wDay << ' '
        << std::setw(2) << time.wHour << ':' << std::setw(2) << time.wMinute << ':'
        << std::setw(2) << time.wSecond << '.' << std::setw(3) << time.wMilliseconds
        << ',' << GetCurrentProcessId() << ",MetricsServer," << csv(client) << ','
        << csv(request) << ',' << csv(operation) << ',' << csv(result) << ',' << csv(object) << '\n';
    g_journal.flush();
}

std::string session_id(const std::shared_ptr<Session>& client) {
    std::lock_guard<std::mutex> lock(g_clients_mutex);
    return client->id.empty() ? "-" : client->id;
}

std::vector<std::string> split(const std::string& line) {
    std::vector<std::string> fields;
    size_t start = 0;
    for (;;) {
        const auto end = line.find(';', start);
        fields.push_back(line.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos) return fields;
        start = end + 1;
    }
}

bool number(const std::string& text, long long low, long long high, long long& value) {
    if (text.empty()) return false;
    value = 0;
    for (char c : text) {
        if (c < '0' || c > '9' || value > (high - (c - '0')) / 10) return false;
        value = value * 10 + c - '0';
    }
    return value >= low && value <= high;
}

bool token(const std::string& text) {
    return !text.empty() && text.size() <= 64 && text.find_first_of(";\r\n") == std::string::npos &&
        text.find('\0') == std::string::npos;
}

bool valid_id(const std::string& id) {
    if (id == "A" || id == "B" || id == "C" || id == "L10") return true;
    return id.size() == 2 && id[0] == 'L' && id[1] >= '1' && id[1] <= '9';
}

bool model(const std::string& text) { return text == "M1" || text == "M2"; }

std::timed_mutex g_pipe_mutex;
HANDLE g_pipe = INVALID_HANDLE_VALUE;
constexpr const wchar_t* kPipeName = L"\\\\.\\pipe\\Lab7InferenceMetrics";

DWORD remaining_ms(Clock::time_point deadline) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return ms > 0 ? static_cast<DWORD>(ms) : 0;
}

void close_pipe() {
    if (g_pipe != INVALID_HANDLE_VALUE) CloseHandle(g_pipe);
    g_pipe = INVALID_HANDLE_VALUE;
}

// Overlapped I/O permits a real deadline even when the helper stops responding.
bool pipe_io(bool writing, char* data, DWORD size, DWORD& transferred, Clock::time_point deadline) {
    if (!remaining_ms(deadline)) return false;
    OVERLAPPED overlap{};
    overlap.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!overlap.hEvent) return false;
    BOOL ok = writing ? WriteFile(g_pipe, data, size, &transferred, &overlap) :
        ReadFile(g_pipe, data, size, &transferred, &overlap);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        const DWORD wait = WaitForSingleObject(overlap.hEvent, remaining_ms(deadline));
        if (wait != WAIT_OBJECT_0) {
            CancelIoEx(g_pipe, &overlap);
            // The OVERLAPPED and buffer must outlive cancellation completion.
            GetOverlappedResult(g_pipe, &overlap, &transferred, TRUE);
            ok = FALSE;
        } else ok = GetOverlappedResult(g_pipe, &overlap, &transferred, FALSE);
    }
    const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    CloseHandle(overlap.hEvent);
    const bool completed = ok && transferred > 0 && Clock::now() <= deadline;
    if (!completed) journal("SERVER", "0", writing ? "PIPE_WRITE" : "PIPE_READ",
        "WIN32:" + std::to_string(error), remaining_ms(deadline) ? "IO_FAILED" : "TIMEOUT");
    return completed;
}

// Lock, connect, write and read share ONE budget. Never retry an uncertain OBS.
bool exchange(const std::string& request, Clock::time_point deadline,
    const std::function<bool(const std::string&)>& validate) {
    std::unique_lock<std::timed_mutex> lock(g_pipe_mutex, std::defer_lock);
    if (!lock.try_lock_until(deadline)) {
        journal("SERVER", "0", "PIPE_LOCK", "TIMEOUT");
        return false;
    }
    if (g_pipe == INVALID_HANDLE_VALUE) {
        g_pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (g_pipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY && remaining_ms(deadline)) {
            if (WaitNamedPipeW(kPipeName, remaining_ms(deadline)))
                g_pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        }
    }
    if (g_pipe == INVALID_HANDLE_VALUE) {
        journal("SERVER", "0", "PIPE_CONNECT", "WIN32:" + std::to_string(GetLastError()));
        return false;
    }
    std::string data = request;
    size_t sent = 0;
    while (sent < data.size()) {
        DWORD written = 0;
        if (!pipe_io(true, &data[sent], static_cast<DWORD>(data.size() - sent), written, deadline)) {
            close_pipe(); return false;
        }
        sent += written;
    }
    std::string reply;
    while (reply.size() < 512) {
        // A byte pipe has no message boundaries. Read to LF without overreading.
        char c = 0;
        DWORD got = 0;
        if (!pipe_io(false, &c, 1, got, deadline)) { close_pipe(); return false; }
        if (c == '\n') {
            if (!reply.empty() && reply.back() == '\r') reply.pop_back();
            if (validate(reply)) return true;
            journal("SERVER", "0", "PIPE_REPLY", "INVALID");
            close_pipe();
            return false;
        }
        reply.push_back(c);
    }
    close_pipe();
    return false;
}

// Nonblocking send and a single deadline cover partial writes and slow readers.
bool send_all(const std::shared_ptr<Session>& client, const std::string& frame,
    Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(1000)) {
    std::unique_lock<std::timed_mutex> lock(client->write_mutex, std::defer_lock);
    if (!lock.try_lock_until(deadline)) {
        client->closing = true;
        journal(session_id(client), "0", "SEND", "LOCK_TIMEOUT");
        return false;
    }
    if (client->closing || client->socket == INVALID_SOCKET || frame.size() > 4096) return false;
    size_t sent = 0;
    while (sent < frame.size() && Clock::now() < deadline) {
        const int n = send(client->socket, frame.data() + sent,
            static_cast<int>(frame.size() - sent), 0);
        if (n > 0) { sent += static_cast<size_t>(n); continue; }
        if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set writes;
            FD_ZERO(&writes);
            FD_SET(client->socket, &writes);
            timeval timeout{0, 20000};
            if (select(0, nullptr, &writes, nullptr, &timeout) != SOCKET_ERROR) continue;
        }
        break;
    }
    if (sent == frame.size()) return true;
    client->closing = true;
    journal(session_id(client), "0", "SEND", "WSA:" + std::to_string(WSAGetLastError()),
        Clock::now() >= deadline ? "TIMEOUT" : "FAILED");
    shutdown(client->socket, SD_BOTH);
    return false;
}

void broadcast_slow(const std::string& event, const std::string& model_name, const std::string& ms) {
    std::vector<std::shared_ptr<Session>> recipients;
    {
        std::lock_guard<std::mutex> lock(g_clients_mutex);
        const unsigned bit = model_name == "M1" ? 1u : 2u;
        for (const auto& client : g_clients)
            if (!client->closing && (client->subscriptions & bit)) recipients.push_back(client);
    }
    const std::string frame = "EVT;SLOW;" + event + ";" + model_name + ";" + ms + "\n";
    // One bounded budget for the whole fanout, without holding the clients mutex.
    const auto deadline = Clock::now() + std::chrono::milliseconds(1000);
    for (const auto& recipient : recipients) {
        const bool sent = send_all(recipient, frame, deadline);
        journal(session_id(recipient), "SLOW", "SLOW", sent ? "SENT" : "SEND_FAILED", event);
    }
}

bool handle_frame(const std::shared_ptr<Session>& client, const std::string& line) {
    const auto f = split(line);
    long long rid = 0;
    const bool valid_rid = f.size() > 1 && number(f[1], 1, (std::numeric_limits<long long>::max)(), rid);
    const std::string req = valid_rid ? f[1] : "0";
    const std::string operation = f.size() > 3 ? f[3] : "PARSE";
    const std::string object = f.size() > 4 ? f[4] : "-";
    auto error = [&](const std::string& code) {
        journal(session_id(client), req, operation, "ERR:" + code, object);
        if (code == "HELPER_ERROR") journal(session_id(client), req, "IPC", "ERR:HELPER_ERROR", operation);
        return send_all(client, "RES;" + req + ";ERR;" + code + "\n");
    };
    if (f.size() < 4 || f[0] != "REQ" || !valid_rid || !valid_id(f[2]) ||
        line.find_first_of("\r\n") != std::string::npos || line.find('\0') != std::string::npos)
        return error("BAD_REQUEST");
    if (!client->request_ids.insert(rid).second) return error("BAD_REQUEST");
    const auto& op = f[3];
    auto ok = [&](const std::string& data) {
        journal(session_id(client), req, op, "OK", object);
        return send_all(client, "RES;" + req + ";OK;" + data + "\n");
    };
    if (op == "HELLO") {
        if (f.size() != 4) return error("BAD_REQUEST");
        std::string failure;
        {
            std::lock_guard<std::mutex> lock(g_clients_mutex);
            if (!client->id.empty()) failure = "BAD_STATE";
            else {
                for (const auto& other : g_clients)
                    if (!other->closing && other->id == f[2]) { failure = "CONFLICT"; break; }
                if (failure.empty()) client->id = f[2];
            }
        }
        return failure.empty() ? ok("CONNECTED") : error(failure);
    }
    std::string state_error;
    {
        std::lock_guard<std::mutex> lock(g_clients_mutex);
        if (client->id.empty()) state_error = "BAD_STATE";
        else if (client->id != f[2]) state_error = "BAD_REQUEST";
    }
    if (!state_error.empty()) return error(state_error);
    if (op == "SUB_ALERT") {
        if (f.size() != 5 || (!model(f[4]) && f[4] != "ALL")) return error("BAD_REQUEST");
        {
            std::lock_guard<std::mutex> lock(g_clients_mutex);
            client->subscriptions |= f[4] == "ALL" ? 3u : (f[4] == "M1" ? 1u : 2u);
        }
        return ok("SUBSCRIBED;" + f[4]);
    }
    if (op == "METRICS") {
        if (f.size() != 4) return error("BAD_REQUEST");
        FILETIME created{}, exited{}, kernel{}, user{};
        PROCESS_MEMORY_COUNTERS memory{};
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) ||
            !GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory))) return error("HELPER_ERROR");
        ULARGE_INTEGER k{}, u{};
        k.LowPart = kernel.dwLowDateTime; k.HighPart = kernel.dwHighDateTime;
        u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
        return ok("pid=" + std::to_string(GetCurrentProcessId()) + ";cpu_ms=" +
            std::to_string((k.QuadPart + u.QuadPart) / 10000) + ";ram_kb=" +
            std::to_string(memory.WorkingSetSize / 1024));
    }
    if (op == "QUIT") {
        if (f.size() != 4) return error("BAD_REQUEST");
        ok("BYE");
        return false;
    }
    if (op != "PROBE" && op != "OBS" && op != "STATS") return error("UNKNOWN_OP");
    long long ms = 0, tokens = 0;
    if (op == "PROBE" && (f.size() != 5 || !token(f[4]))) return error("BAD_REQUEST");
    if (op == "STATS" && f.size() != 5) return error("BAD_REQUEST");
    if (op == "STATS" && !model(f[4])) return error("NOT_FOUND");
    if (op == "OBS" && (f.size() != 9 || !token(f[4]) || !model(f[5]) ||
        !number(f[6], 1, 100000, ms) || !number(f[7], 0, 100000, tokens) ||
        (f[8] != "OK" && f[8] != "ERR"))) return error("BAD_REQUEST");
    std::string request = op + ";" + req + ";" + f[2];
    for (size_t i = 4; i < f.size(); ++i) request += ";" + f[i];
    request += '\n';
    std::string response;
    bool helper_error = false;
    const auto deadline = Clock::now() + std::chrono::milliseconds(8500);
    const bool exchanged = exchange(request, deadline, [&](const std::string& reply) {
        const auto a = split(reply);
        if (a.size() == 3 && a[0] == "ERR" && a[1] == req &&
            (a[2] == "BAD_REQUEST" || a[2] == "UNKNOWN_OP" || a[2] == "NOT_FOUND" ||
             a[2] == "DUPLICATE" || a[2] == "BUSY")) {
            response = a[2]; helper_error = true; return true;
        }
        if (a.size() >= 3 && a[0] == "ACK" && a[1] == req && a[2] == op) {
            if (op == "PROBE" && a.size() == 4 && a[3] == f[4]) { response = a[3]; return true; }
            if (op == "OBS") {
                const bool slow = f[8] == "OK" && ms >= 300;
                if ((!slow && a.size() == 4 && a[3] == "NORMAL") ||
                    (slow && a.size() == 7 && a[3] == "SLOW" && a[4] == f[4] &&
                        a[5] == f[5] && a[6] == std::to_string(ms))) { response = "ACCEPTED"; return true; }
            }
            if (op == "STATS" && a.size() == 9 && a[3] == f[4]) {
                long long total = 0, successful = 0, failed = 0, mean = 0, sum = 0;
                if (number(a[4], 0, 1000, total) && number(a[5], 0, total, successful) &&
                    number(a[6], 0, total, failed) && total == successful + failed &&
                    number(a[8], 0, 100000000, sum) &&
                    ((successful == 0 && a[7] == "NA" && sum == 0) ||
                     (successful > 0 && number(a[7], 1, 100000, mean)))) {
                    response = a[3] + ";total=" + a[4] + ";ok=" + a[5] + ";err=" + a[6] +
                        ";mean_ms=" + a[7] + ";tokens=" + a[8];
                    return true;
                }
            }
        }
        return false;
    });
    if (!exchanged) return error("HELPER_ERROR");
    if (helper_error) return error(response);
    const bool sent = ok(response);
    if (op == "OBS" && f[8] == "OK" && ms >= 300) broadcast_slow(f[4], f[5], std::to_string(ms));
    return sent;
}

void serve_client(std::shared_ptr<Session> client) {
    std::string buffer;
    bool keep = true;
    while (keep && !stopping() && !client->closing) {
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(client->socket, &reads);
        timeval timeout{0, 100000};
        const int ready = select(0, &reads, nullptr, nullptr, &timeout);
        if (ready == 0) continue;
        if (ready == SOCKET_ERROR) {
            journal(session_id(client), "0", "RECV", "WSA:" + std::to_string(WSAGetLastError()));
            break;
        }
        char chunk[512];
        const int n = recv(client->socket, chunk, sizeof(chunk), 0);
        if (n == 0) break;
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) continue;
            journal(session_id(client), "0", "RECV", "WSA:" + std::to_string(WSAGetLastError()));
            break;
        }
        for (int i = 0; i < n && keep && !stopping() && !client->closing; ++i) {
            buffer.push_back(chunk[i]);
            if (buffer.size() > 512 || (buffer.size() == 512 && chunk[i] != '\n')) {
                const auto f = split(buffer);
                long long rid = 0;
                const std::string req = f.size() > 1 && number(f[1], 1,
                    (std::numeric_limits<long long>::max)(), rid) ? f[1] : "0";
                journal(session_id(client), req, "FRAME", "ERR:BAD_REQUEST", "TOO_LONG");
                send_all(client, "RES;" + req + ";ERR;BAD_REQUEST\n");
                keep = false; // Close instead of buffering an unlimited invalid frame.
            } else if (chunk[i] == '\n') {
                buffer.pop_back();
                if (!buffer.empty() && buffer.back() == '\r') buffer.pop_back();
                keep = handle_frame(client, buffer);
                buffer.clear();
            }
        }
    }
    journal(session_id(client), "0", "DISCONNECT", buffer.empty() ? "CLOSED" : "INCOMPLETE_FRAME");
    {
        std::lock_guard<std::mutex> lock(g_clients_mutex);
        client->closing = true;
        client->subscriptions = 0;
    }
    {
        std::lock_guard<std::timed_mutex> lock(client->write_mutex);
        client->closing = true;
        shutdown(client->socket, SD_BOTH);
        closesocket(client->socket);
        client->socket = INVALID_SOCKET;
    }
    client->done = true;
}
} // namespace

int main(int argc, char** argv) {
    int port = 50707;
    if (argc != 1) {
        if (argc != 3 || std::string(argv[1]) != "--port") return 1;
        const std::string value = argv[2];
        if (value.empty() || value.size() > 5 || value.find_first_not_of("0123456789") != std::string::npos) return 1;
        port = std::stoi(value);
        if (port < 1 || port > 65535) return 1;
    }
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stop) return 1;
    g_journal.open("server_journal.csv", std::ios::trunc);
    if (!g_journal) { std::cerr << "Cannot open server_journal.csv\n"; CloseHandle(g_stop); return 1; }
    g_journal << "timestamp,pid,role,client_id,request_id,operation,result,object_id\n";
    SetConsoleCtrlHandler(console_control, TRUE);
    WSADATA wsa{};
    const int startup = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (startup != 0) {
        std::cerr << "WSAStartup failed: " << startup << '\n';
        SetConsoleCtrlHandler(console_control, FALSE);
        CloseHandle(g_stop);
        return 1;
    }
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    BOOL exclusive = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
        reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    u_long nonblocking = 1;
    if (listener == INVALID_SOCKET ||
        bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR ||
        listen(listener, SOMAXCONN) == SOCKET_ERROR ||
        ioctlsocket(listener, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        std::cerr << "[MetricsServer] Listener failed: " << WSAGetLastError() << '\n';
        if (listener != INVALID_SOCKET) closesocket(listener);
        WSACleanup();
        SetConsoleCtrlHandler(console_control, FALSE);
        CloseHandle(g_stop);
        return 1;
    }
    std::cout << "[MetricsServer] PID=" << GetCurrentProcessId()
        << " listening on 127.0.0.1:" << port << std::endl;
    journal("-", "0", "START", "OK", std::to_string(port));
    struct Worker { std::shared_ptr<Session> client; std::thread thread; };
    std::vector<Worker> workers;
    while (!stopping()) {
        // Reap completed threads throughout the run, not only at shutdown.
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->client->done) {
                it->thread.join();
                it = workers.erase(it);
            } else ++it;
        }
        {
            std::lock_guard<std::mutex> lock(g_clients_mutex);
            for (auto it = g_clients.begin(); it != g_clients.end();) {
                if ((*it)->done) it = g_clients.erase(it); else ++it;
            }
        }
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(listener, &reads);
        timeval timeout{0, 100000};
        const int ready = select(0, &reads, nullptr, nullptr, &timeout);
        if (ready == 0) continue;
        if (ready == SOCKET_ERROR) { SetEvent(g_stop); break; }
        SOCKET socket = accept(listener, nullptr, nullptr);
        if (socket == INVALID_SOCKET) continue;
        if (ioctlsocket(socket, FIONBIO, &nonblocking) == SOCKET_ERROR) {
            closesocket(socket);
            continue;
        }
        auto client = std::make_shared<Session>(socket);
        journal("-", "0", "CONNECT", "OK");
        {
            std::lock_guard<std::mutex> lock(g_clients_mutex);
            g_clients.push_back(client);
        }
        workers.push_back({client, std::thread(serve_client, client)});
    }
    closesocket(listener);
    for (auto& worker : workers) worker.client->closing = true;
    for (auto& worker : workers) worker.thread.join();
    g_clients.clear();
    // The helper supports SHUTDOWN; do it only after all client transactions end.
    const bool helper_stopped = exchange("SHUTDOWN;1;SERVER\n", Clock::now() + std::chrono::milliseconds(1000),
        [](const std::string& reply) { return reply == "ACK;1;SHUTDOWN;OK"; });
    journal("-", "1", "SHUTDOWN", helper_stopped ? "OK" : "ERR:HELPER_ERROR");
    close_pipe();
    WSACleanup();
    SetConsoleCtrlHandler(console_control, FALSE);
    CloseHandle(g_stop);
    std::cout << "[MetricsServer] Stopped cleanly." << std::endl;
    journal("-", "0", "STOP", "OK");
    return 0;
}
