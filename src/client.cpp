// MetricsClient - TCP-клієнт служби InferenceMetrics (ЛР7, варіант 7).
// Відповідальний: Наконечний Микола.
//
// Збирання: cl /std:c++17 /EHsc /W4 /O2 src\client.cpp Ws2_32.lib /Fo:out\ /Fe:out\client.exe
// Запуск:   out\client.exe --port 50707 --id A
//
// Протокол (README.md, розділ 2):
//   REQ;<request_id>;<client_id>;<OP>;<arg1>;...\n   (до 512 Б)
//   RES;<request_id>;OK;...  /  RES;<request_id>;ERR;<code>
//   EVT;SLOW;<event_id>;<model>;<ms>                  (асинхронно, до 4096 Б)

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "Ws2_32.lib")

namespace {

constexpr size_t kMaxRes = 4096;  // максимальний розмір RES/EVT разом з LF

// Коди завершення процесу.
constexpr int kExitOk = 0;
constexpr int kExitUsage = 1;
constexpr int kExitNetwork = 2;
constexpr int kExitConnectionLost = 3;
constexpr int kExitHelloRejected = 4;

std::mutex g_out_mu;  // захищає вивід у консоль

void say(const std::string& text) {
    std::lock_guard<std::mutex> lk(g_out_mu);
    std::cout << text << std::endl;
}

struct Options {
    std::string host = "127.0.0.1";
    unsigned short port = 50707;
    std::string id;
};

void usage() {
    std::fprintf(stderr, "usage: client.exe --port <port> --id <A|B|C|L1..L10>\n");
}

// Допустимі логічні ID з README: A, B, C, L1..L10.
bool valid_client_id(const std::string& id) {
    if (id == "A" || id == "B" || id == "C") return true;
    if (id.size() < 2 || id.size() > 3 || id[0] != 'L') return false;
    for (size_t i = 1; i < id.size(); ++i)
        if (!std::isdigit(static_cast<unsigned char>(id[i]))) return false;
    const int n = std::atoi(id.c_str() + 1);
    return n >= 1 && n <= 10 && std::to_string(n) == id.substr(1);
}

bool parse_args(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) {
            char* end = nullptr;
            const long p = std::strtol(argv[++i], &end, 10);
            if (*end != '\0' || p < 1 || p > 65535) return false;
            opt.port = static_cast<unsigned short>(p);
        } else if (a == "--id" && i + 1 < argc) {
            opt.id = argv[++i];
        } else {
            return false;
        }
    }
    return valid_client_id(opt.id);
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

// Підключення до 127.0.0.1:<port>. При помилці повертає INVALID_SOCKET,
// код помилки лишається у WSAGetLastError().
SOCKET connect_to(const Options& opt) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(opt.port);
    if (inet_pton(AF_INET, opt.host.c_str(), &addr.sin_addr) != 1) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        const int err = WSAGetLastError();
        closesocket(s);
        WSASetLastError(err);
        return INVALID_SOCKET;
    }
    return s;
}

// send() може передати лише частину буфера, тому надсилаємо в циклі до кінця.
bool send_all(SOCKET s, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const int n = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (n == SOCKET_ERROR) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

// TCP - це потік байтів: один recv() може містити пів кадру або кілька кадрів.
// LineReader накопичує байти до '\n' і віддає по одному кадру.
class LineReader {
public:
    enum class Result { Line, Closed, Error, TooLong };

    explicit LineReader(SOCKET s) : sock_(s) {}

    Result next(std::string& line) {
        for (;;) {
            const size_t pos = buf_.find('\n');
            if (pos != std::string::npos) {
                if (pos + 1 > kMaxRes) return Result::TooLong;
                line = buf_.substr(0, pos);
                buf_.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();  // \r перед \n відкидається
                return Result::Line;
            }
            if (buf_.size() >= kMaxRes) return Result::TooLong;  // кадр без LF задовгий

            char chunk[1024];
            const int n = recv(sock_, chunk, static_cast<int>(sizeof(chunk)), 0);
            if (n == 0) return Result::Closed;  // сервер закрив з'єднання (EOF)
            if (n == SOCKET_ERROR) {
                last_error_ = WSAGetLastError();
                return Result::Error;
            }
            buf_.append(chunk, static_cast<size_t>(n));
        }
    }

    int last_error() const { return last_error_; }

private:
    SOCKET sock_;
    std::string buf_;
    int last_error_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) {
        usage();
        return kExitUsage;
    }

    say("MetricsClient id=" + opt.id + " PID=" + std::to_string(GetCurrentProcessId()));

    WSADATA wsa;
    const int wsa_rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wsa_rc != 0) {
        say("WSAStartup failed: " + std::to_string(wsa_rc));
        return kExitNetwork;
    }

    SOCKET s = connect_to(opt);
    if (s == INVALID_SOCKET) {
        say("cannot connect to " + opt.host + ":" + std::to_string(opt.port) +
            ", WSA error " + std::to_string(WSAGetLastError()));
        WSACleanup();
        return kExitNetwork;
    }
    say("connected to " + opt.host + ":" + std::to_string(opt.port));

    int exit_code = kExitOk;

    // Автоматичний HELLO - перший запит сеансу.
    const std::string hello = "REQ;1;" + opt.id + ";HELLO\n";
    LineReader in(s);
    std::string reply;
    if (!send_all(s, hello) || in.next(reply) != LineReader::Result::Line) {
        say("!! connection lost during HELLO");
        exit_code = kExitConnectionLost;
    } else {
        say(">> " + reply);
        const std::vector<std::string> f = split(reply, ';');
        if (f.size() < 3 || f[2] != "OK") {
            say("!! HELLO rejected (id " + opt.id + " is busy?)");
            exit_code = kExitHelloRejected;
        }
    }

    closesocket(s);
    WSACleanup();
    say("client " + opt.id + " finished, exit code " + std::to_string(exit_code));
    return exit_code;
}
