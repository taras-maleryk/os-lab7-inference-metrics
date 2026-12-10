// MetricsServer - Vsevolod Melekhin, PZ-23. Protocol: README.md.
// AI assistance: OpenAI Codex; verified by native MSVC builds and local runs.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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
};

std::mutex g_clients_mutex;
std::vector<std::shared_ptr<Session>> g_clients;

// Nonblocking send and a single deadline cover partial writes and slow readers.
bool send_all(const std::shared_ptr<Session>& client, const std::string& frame) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(1000);
    std::unique_lock<std::timed_mutex> lock(client->write_mutex, std::defer_lock);
    if (!lock.try_lock_until(deadline)) {
        client->closing = true;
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
    shutdown(client->socket, SD_BOTH);
    return false;
}

bool handle_frame(const std::shared_ptr<Session>& client, const std::string&) {
    return send_all(client, "RES;0;ERR;BAD_REQUEST\n");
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
        if (ready == SOCKET_ERROR) break;
        char chunk[512];
        const int n = recv(client->socket, chunk, sizeof(chunk), 0);
        if (n == 0) break;
        if (n == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) continue;
            break;
        }
        for (int i = 0; i < n && keep; ++i) {
            buffer.push_back(chunk[i]);
            if (buffer.size() > 512 || (buffer.size() == 512 && chunk[i] != '\n')) {
                send_all(client, "RES;0;ERR;BAD_REQUEST\n");
                keep = false; // Close instead of buffering an unlimited invalid frame.
            } else if (chunk[i] == '\n') {
                buffer.pop_back();
                if (!buffer.empty() && buffer.back() == '\r') buffer.pop_back();
                keep = handle_frame(client, buffer);
                buffer.clear();
            }
        }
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
    SetConsoleCtrlHandler(console_control, TRUE);
    WSADATA wsa{};
    const int startup = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (startup != 0) { CloseHandle(g_stop); return 1; }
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
    WSACleanup();
    SetConsoleCtrlHandler(console_control, FALSE);
    CloseHandle(g_stop);
    std::cout << "[MetricsServer] Stopped cleanly." << std::endl;
    return 0;
}
