#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

    constexpr const wchar_t* kDefaultPipeName = L"\\\\.\\pipe\\Lab7InferenceMetrics";
    constexpr size_t kMaxFrameBytes = 512;

    std::atomic<bool> g_stop_requested{ false };
    HANDLE g_main_thread_handle = nullptr;

    BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
        if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
            ctrl_type == CTRL_CLOSE_EVENT) {
            g_stop_requested.store(true);
            if (g_main_thread_handle != nullptr) {
                CancelSynchronousIo(g_main_thread_handle);
            }
            return TRUE;
        }
        return FALSE;
    }

    std::vector<std::string> split_semicolon(const std::string& line) {
        std::vector<std::string> parts;
        size_t start = 0;
        while (true) {
            const size_t pos = line.find(';', start);
            if (pos == std::string::npos) {
                parts.push_back(line.substr(start));
                break;
            }
            parts.push_back(line.substr(start, pos - start));
            start = pos + 1;
        }
        return parts;
    }

    bool parse_strict_int64(const std::string& s, int64_t min_val, int64_t max_val, int64_t& out) {
        if (s.empty()) {
            return false;
        }
        size_t idx = 0;
        bool negative = false;
        if (s[0] == '-') {
            negative = true;
            idx = 1;
        }
        else if (s[0] == '+') {
            return false;
        }
        if (idx >= s.size()) {
            return false;
        }
        int64_t value = 0;
        for (; idx < s.size(); ++idx) {
            const unsigned char ch = static_cast<unsigned char>(s[idx]);
            if (ch < '0' || ch > '9') {
                return false;
            }
            const int digit = ch - '0';
            if (value > (std::numeric_limits<int64_t>::max() - digit) / 10) {
                return false;
            }
            value = value * 10 + digit;
        }
        if (negative) {
            value = -value;
        }
        if (value < min_val || value > max_val) {
            return false;
        }
        out = value;
        return true;
    }

    bool is_valid_token(const std::string& s) {
        if (s.empty() || s.size() > 64) {
            return false;
        }
        for (char c : s) {
            if (c == ';' || c == '\r' || c == '\n') {
                return false;
            }
        }
        return true;
    }

    bool write_all_pipe(HANDLE pipe, const std::string& data) {
        const char* ptr = data.data();
        size_t remaining = data.size();
        while (remaining > 0) {
            const DWORD chunk = static_cast<DWORD>(remaining > 4096 ? 4096 : remaining);
            DWORD written = 0;
            if (!WriteFile(pipe, ptr, chunk, &written, nullptr) || written == 0) {
                return false;
            }
            ptr += written;
            remaining -= written;
        }
        return true;
    }

    enum class ReadStatus {
        Ok,
        Eof,
        TooLong,
        Error
    };

    ReadStatus read_line_pipe(HANDLE pipe, std::string& rx_buffer, std::string& out_line) {
        bool discarding_oversized = false;
        while (true) {
            const size_t lf_pos = rx_buffer.find('\n');
            if (lf_pos != std::string::npos) {
                const size_t frame_len = lf_pos + 1;
                if (discarding_oversized || frame_len > kMaxFrameBytes) {
                    rx_buffer.erase(0, frame_len);
                    return ReadStatus::TooLong;
                }
                out_line = rx_buffer.substr(0, lf_pos);
                if (!out_line.empty() && out_line.back() == '\r') {
                    out_line.pop_back();
                }
                rx_buffer.erase(0, frame_len);
                return ReadStatus::Ok;
            }

            if (rx_buffer.size() >= kMaxFrameBytes) {
                discarding_oversized = true;
                rx_buffer.clear();
            }

            char chunk[512];
            DWORD bytes_read = 0;
            const BOOL ok = ReadFile(pipe, chunk, sizeof(chunk), &bytes_read, nullptr);
            if (!ok) {
                const DWORD err = GetLastError();
                if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                    return ReadStatus::Eof;
                }
                return ReadStatus::Error;
            }
            if (bytes_read == 0) {
                return ReadStatus::Eof;
            }
            rx_buffer.append(chunk, bytes_read);
        }
    }

    std::wstring utf8_to_wide(const std::string& input) {
        if (input.empty()) {
            return {};
        }
        const int needed = MultiByteToWideChar(CP_UTF8, 0, input.c_str(), -1, nullptr, 0);
        if (needed <= 0) {
            return {};
        }
        std::wstring result(static_cast<size_t>(needed - 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, input.c_str(), -1, &result[0], needed);
        return result;
    }

    std::string handle_frame(const std::string& line, bool& should_shutdown) {
        should_shutdown = false;
        const auto fields = split_semicolon(line);
        if (fields.size() < 3) {
            return "ERR;0;BAD_REQUEST\n";
        }

        const std::string& op = fields[0];
        const std::string& req_id = fields[1];
        const std::string& client_id = fields[2];

        int64_t parsed_req_id = 0;
        if (!parse_strict_int64(req_id, 1, std::numeric_limits<int64_t>::max(), parsed_req_id) ||
            !is_valid_token(client_id)) {
            return "ERR;" + (req_id.empty() ? "0" : req_id) + ";BAD_REQUEST\n";
        }

        if (op == "PROBE") {
            if (fields.size() != 4 || !is_valid_token(fields[3])) {
                return "ERR;" + req_id + ";BAD_REQUEST\n";
            }
            return "ACK;" + req_id + ";PROBE;" + fields[3] + "\n";
        }

        if (op == "SHUTDOWN") {
            should_shutdown = true;
            return "ACK;" + req_id + ";SHUTDOWN;OK\n";
        }

        return "ERR;" + req_id + ";UNKNOWN_OP\n";
    }

} // namespace

int main(int argc, char* argv[]) {
    std::wstring pipe_name = kDefaultPipeName;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--pipe" && i + 1 < argc) {
            pipe_name = utf8_to_wide(argv[++i]);
        }
        else {
            std::cerr << "Usage: aggregator.exe [--pipe \\\\.\\pipe\\Name]\n";
            return 1;
        }
    }

    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
        GetCurrentProcess(), &g_main_thread_handle,
        0, FALSE, DUPLICATE_SAME_ACCESS)) {
        g_main_thread_handle = nullptr;
    }
    if (!SetConsoleCtrlHandler(console_ctrl_handler, TRUE)) {
        std::cerr << "[Aggregator] Warning: SetConsoleCtrlHandler failed, error="
            << GetLastError() << '\n';
    }

    const DWORD pid = GetCurrentProcessId();
    std::wcout << L"[Aggregator] Started. PID=" << pid
        << L", Pipe=" << pipe_name << L'\n';

    while (!g_stop_requested.load()) {
        HANDLE hPipe = CreateNamedPipeW(
            pipe_name.c_str(),
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1,
            4096,
            4096,
            0,
            nullptr);

        if (hPipe == INVALID_HANDLE_VALUE) {
            std::cerr << "[Aggregator] CreateNamedPipeW failed, error="
                << GetLastError() << '\n';
            break;
        }

        std::cout << "[Aggregator] Waiting for MetricsServer connection...\n";
        const BOOL connected = ConnectNamedPipe(hPipe, nullptr);
        const DWORD connect_err = connected ? ERROR_SUCCESS : GetLastError();

        if (!connected && connect_err != ERROR_PIPE_CONNECTED) {
            CloseHandle(hPipe);
            if (g_stop_requested.load()) {
                break;
            }
            std::cerr << "[Aggregator] ConnectNamedPipe failed, error="
                << connect_err << '\n';
            continue;
        }

        std::cout << "[Aggregator] MetricsServer connected.\n";

        std::string rx_buffer;
        while (!g_stop_requested.load()) {
            std::string line;
            const ReadStatus st = read_line_pipe(hPipe, rx_buffer, line);
            if (st == ReadStatus::Eof) {
                std::cout << "[Aggregator] MetricsServer disconnected (EOF).\n";
                break;
            }
            if (st == ReadStatus::TooLong) {
                if (!write_all_pipe(hPipe, "ERR;0;BAD_REQUEST\n")) {
                    break;
                }
                continue;
            }
            if (st == ReadStatus::Error) {
                if (!g_stop_requested.load()) {
                    std::cerr << "[Aggregator] ReadFile failed, error="
                        << GetLastError() << '\n';
                }
                break;
            }

            bool should_shutdown = false;
            const std::string reply = handle_frame(line, should_shutdown);
            if (!write_all_pipe(hPipe, reply)) {
                std::cerr << "[Aggregator] WriteFile failed, error="
                    << GetLastError() << '\n';
                break;
            }
            if (should_shutdown) {
                g_stop_requested.store(true);
                break;
            }
        }

        FlushFileBuffers(hPipe);
        DisconnectNamedPipe(hPipe);
        CloseHandle(hPipe);
    }

    std::cout << "[Aggregator] Stopped cleanly. PID=" << pid << '\n';

    if (g_main_thread_handle != nullptr) {
        CloseHandle(g_main_thread_handle);
        g_main_thread_handle = nullptr;
    }
    return 0;
}