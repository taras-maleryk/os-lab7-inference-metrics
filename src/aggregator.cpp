#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

    constexpr const wchar_t* kDefaultPipeName = L"\\\\.\\pipe\\Lab7InferenceMetrics";
    constexpr const char* kDefaultMetricsPath = "inference_metrics.csv";
    constexpr const char* kDefaultJournalPath = "aggregator_journal.csv";

    constexpr size_t kMaxFrameBytes = 512;
    constexpr size_t kMaxStoredEvents = 1000;
    constexpr int64_t kSlowThresholdMs = 300;
    constexpr int64_t kMinMs = 1;
    constexpr int64_t kMaxMs = 100000;
    constexpr int64_t kMinTokens = 0;
    constexpr int64_t kMaxTokens = 100000;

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

    struct ModelStats {
        int64_t total = 0;
        int64_t ok = 0;
        int64_t err = 0;
        int64_t ok_ms_sum = 0;
        int64_t ok_tokens_sum = 0;

        std::string mean_ms_str() const {
            if (ok == 0) {
                return "NA";
            }
            return std::to_string(ok_ms_sum / ok);
        }
    };

    std::string current_timestamp_iso() {
        using namespace std::chrono;
        const auto now = system_clock::now();
        const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
        const std::time_t now_t = system_clock::to_time_t(now);
        std::tm tm_buf{};
        localtime_s(&tm_buf, &now_t);

        std::ostringstream oss;
        oss << std::put_time(&tm_buf, "%Y-%m-%d %H:%M:%S") << '.'
            << std::setw(3) << std::setfill('0') << ms.count();
        return oss.str();
    }

    std::string sanitize_csv(const std::string& value) {
        std::string out;
        out.reserve(value.size());
        for (char c : value) {
            if (c == ',' || c == '\r' || c == '\n') {
                out.push_back('_');
            }
            else {
                out.push_back(c);
            }
        }
        return out;
    }

    class JournalWriter {
    public:
        explicit JournalWriter(const std::string& path) : pid_(GetCurrentProcessId()) {
            file_.open(path, std::ios::out | std::ios::trunc);
            if (file_.is_open()) {
                file_ << "timestamp,pid,role,client_id,request_id,operation,result,object_id\n";
                file_.flush();
            }
        }

        void log(const std::string& client_id,
            const std::string& request_id,
            const std::string& operation,
            const std::string& result,
            const std::string& object_id) {
            if (!file_.is_open()) {
                return;
            }
            file_ << current_timestamp_iso() << ','
                << pid_ << ','
                << "Aggregator" << ','
                << sanitize_csv(client_id) << ','
                << sanitize_csv(request_id) << ','
                << sanitize_csv(operation) << ','
                << sanitize_csv(result) << ','
                << sanitize_csv(object_id) << '\n';
            file_.flush();
        }

    private:
        DWORD pid_;
        std::ofstream file_;
    };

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

    class AggregatorEngine {
    public:
        AggregatorEngine(std::string metrics_path, JournalWriter& journal)
            : metrics_path_(std::move(metrics_path)), journal_(journal) {
            write_metrics_csv();
        }

        std::string handle_frame(const std::string& line, bool& should_shutdown) {
            should_shutdown = false;
            const auto fields = split_semicolon(line);
            if (fields.size() < 3) {
                journal_.log("-", "0", "PARSE", "ERR:BAD_REQUEST", "-");
                return "ERR;0;BAD_REQUEST\n";
            }

            const std::string& op = fields[0];
            const std::string& req_id = fields[1];
            const std::string& client_id = fields[2];

            int64_t parsed_req_id = 0;
            if (!parse_strict_int64(req_id, 1, std::numeric_limits<int64_t>::max(), parsed_req_id) ||
                !is_valid_token(client_id)) {
                journal_.log(client_id, req_id, op, "ERR:BAD_REQUEST", "-");
                return "ERR;" + (req_id.empty() ? "0" : req_id) + ";BAD_REQUEST\n";
            }

            if (op == "PROBE") {
                if (fields.size() != 4 || !is_valid_token(fields[3])) {
                    journal_.log(client_id, req_id, "PROBE", "ERR:BAD_REQUEST", "-");
                    return "ERR;" + req_id + ";BAD_REQUEST\n";
                }
                const std::string& token = fields[3];
                journal_.log(client_id, req_id, "PROBE", "ACK", token);
                return "ACK;" + req_id + ";PROBE;" + token + "\n";
            }

            if (op == "OBS") {
                return handle_obs(fields, req_id, client_id);
            }

            if (op == "STATS") {
                return handle_stats(fields, req_id, client_id);
            }

            if (op == "SHUTDOWN") {
                should_shutdown = true;
                journal_.log(client_id, req_id, "SHUTDOWN", "ACK", "-");
                return "ACK;" + req_id + ";SHUTDOWN;OK\n";
            }

            journal_.log(client_id, req_id, op, "ERR:UNKNOWN_OP", "-");
            return "ERR;" + req_id + ";UNKNOWN_OP\n";
        }

    private:
        ModelStats* find_model(const std::string& model) {
            if (model == "M1") {
                return &m1_;
            }
            if (model == "M2") {
                return &m2_;
            }
            return nullptr;
        }

        std::string handle_obs(const std::vector<std::string>& fields,
            const std::string& req_id,
            const std::string& client_id) {
            // OBS;<req_id>;<client_id>;<event_id>;<model>;<ms>;<tokens>;<status>
            if (fields.size() != 8) {
                journal_.log(client_id, req_id, "OBS", "ERR:BAD_REQUEST", "-");
                return "ERR;" + req_id + ";BAD_REQUEST\n";
            }

            const std::string& event_id = fields[3];
            const std::string& model = fields[4];
            const std::string& ms_str = fields[5];
            const std::string& tokens_str = fields[6];
            const std::string& status = fields[7];

            if (!is_valid_token(event_id)) {
                journal_.log(client_id, req_id, "OBS", "ERR:BAD_REQUEST", event_id);
                return "ERR;" + req_id + ";BAD_REQUEST\n";
            }

            ModelStats* stats = find_model(model);
            if (stats == nullptr) {
                journal_.log(client_id, req_id, "OBS", "ERR:BAD_REQUEST", event_id);
                return "ERR;" + req_id + ";BAD_REQUEST\n";
            }

            int64_t ms = 0;
            int64_t tokens = 0;
            if (!parse_strict_int64(ms_str, kMinMs, kMaxMs, ms) ||
                !parse_strict_int64(tokens_str, kMinTokens, kMaxTokens, tokens)) {
                journal_.log(client_id, req_id, "OBS", "ERR:BAD_REQUEST", event_id);
                return "ERR;" + req_id + ";BAD_REQUEST\n";
            }

            if (status != "OK" && status != "ERR") {
                journal_.log(client_id, req_id, "OBS", "ERR:BAD_REQUEST", event_id);
                return "ERR;" + req_id + ";BAD_REQUEST\n";
            }

            if (seen_event_ids_.find(event_id) != seen_event_ids_.end()) {
                journal_.log(client_id, req_id, "OBS", "ERR:DUPLICATE", event_id);
                return "ERR;" + req_id + ";DUPLICATE\n";
            }

            if (seen_event_ids_.size() >= kMaxStoredEvents) {
                journal_.log(client_id, req_id, "OBS", "ERR:BUSY", event_id);
                return "ERR;" + req_id + ";BUSY\n";
            }

            seen_event_ids_.insert(event_id);
            stats->total += 1;
            bool is_slow = false;
            if (status == "OK") {
                stats->ok += 1;
                stats->ok_ms_sum += ms;
                stats->ok_tokens_sum += tokens;
                if (ms >= kSlowThresholdMs) {
                    is_slow = true;
                }
            }
            else {
                stats->err += 1;
            }

            write_metrics_csv();
            journal_.log(client_id, req_id, "OBS", "ACCEPTED", event_id);

            if (is_slow) {
                journal_.log(client_id, "SLOW", "ALERT_DETECTED", "SLOW", event_id);
                return "ACK;" + req_id + ";OBS;SLOW;" + event_id + ";" + model + ";" +
                    std::to_string(ms) + "\n";
            }
            return "ACK;" + req_id + ";OBS;NORMAL\n";
        }

        std::string handle_stats(const std::vector<std::string>& fields,
            const std::string& req_id,
            const std::string& client_id) {
            // STATS;<req_id>;<client_id>;<model>
            if (fields.size() != 4) {
                journal_.log(client_id, req_id, "STATS", "ERR:BAD_REQUEST", "-");
                return "ERR;" + req_id + ";BAD_REQUEST\n";
            }

            const std::string& model = fields[3];
            ModelStats* stats = find_model(model);
            if (stats == nullptr) {
                journal_.log(client_id, req_id, "STATS", "ERR:NOT_FOUND", model);
                return "ERR;" + req_id + ";NOT_FOUND\n";
            }

            journal_.log(client_id, req_id, "STATS", "ACK", model);
            std::ostringstream oss;
            oss << "ACK;" << req_id << ";STATS;" << model << ';'
                << stats->total << ';'
                << stats->ok << ';'
                << stats->err << ';'
                << stats->mean_ms_str() << ';'
                << stats->ok_tokens_sum << '\n';
            return oss.str();
        }

        void write_metrics_csv() const {
            const std::string tmp_path = metrics_path_ + ".tmp";
            std::ofstream out(tmp_path, std::ios::out | std::ios::trunc);
            if (!out.is_open()) {
                std::cerr << "[Aggregator] Failed to open " << tmp_path << " for writing.\n";
                return;
            }
            out << "model,total,ok,err,mean_ms,tokens\n";
            out << "M1," << m1_.total << ',' << m1_.ok << ',' << m1_.err << ','
                << m1_.mean_ms_str() << ',' << m1_.ok_tokens_sum << '\n';
            out << "M2," << m2_.total << ',' << m2_.ok << ',' << m2_.err << ','
                << m2_.mean_ms_str() << ',' << m2_.ok_tokens_sum << '\n';
            out.flush();
            const bool write_ok = out.good();
            out.close();

            if (!write_ok) {
                std::cerr << "[Aggregator] Error while writing " << tmp_path << '\n';
                return;
            }

            const std::wstring w_tmp = utf8_to_wide(tmp_path);
            const std::wstring w_dst = utf8_to_wide(metrics_path_);
            if (!MoveFileExW(w_tmp.c_str(), w_dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                std::cerr << "[Aggregator] MoveFileExW failed, error=" << GetLastError() << '\n';
            }
        }

        std::string metrics_path_;
        JournalWriter& journal_;
        ModelStats m1_;
        ModelStats m2_;
        std::unordered_set<std::string> seen_event_ids_;
    };

} // namespace

int main(int argc, char* argv[]) {
    std::wstring pipe_name = kDefaultPipeName;
    std::string metrics_path = kDefaultMetricsPath;
    std::string journal_path = kDefaultJournalPath;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--pipe" && i + 1 < argc) {
            pipe_name = utf8_to_wide(argv[++i]);
        }
        else if (arg == "--metrics" && i + 1 < argc) {
            metrics_path = argv[++i];
        }
        else if (arg == "--journal" && i + 1 < argc) {
            journal_path = argv[++i];
        }
        else {
            std::cerr << "Usage: aggregator.exe [--pipe \\\\.\\pipe\\Name] "
                "[--metrics inference_metrics.csv] "
                "[--journal aggregator_journal.csv]\n";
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
    JournalWriter journal(journal_path);
    AggregatorEngine engine(metrics_path, journal);

    std::wcout << L"[Aggregator] Started. PID=" << pid
        << L", Pipe=" << pipe_name << L'\n';
    journal.log("-", "0", "START", "OK", std::to_string(pid));

    while (!g_stop_requested.load()) {
        HANDLE hPipe = CreateNamedPipeW(
            pipe_name.c_str(),
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1,     // single server instance for MetricsServer
            4096,  // out buffer size
            4096,  // in buffer size
            0,     // default timeout
            nullptr);

        if (hPipe == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            std::cerr << "[Aggregator] CreateNamedPipeW failed, error=" << err << '\n';
            journal.log("-", "0", "PIPE_CREATE", "ERR:" + std::to_string(err), "-");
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
            std::cerr << "[Aggregator] ConnectNamedPipe failed, error=" << connect_err << '\n';
            journal.log("-", "0", "PIPE_CONNECT", "ERR:" + std::to_string(connect_err), "-");
            continue;
        }

        std::cout << "[Aggregator] MetricsServer connected.\n";
        journal.log("SERVER", "0", "CONNECT", "OK", "-");

        std::string rx_buffer;
        while (!g_stop_requested.load()) {
            std::string line;
            const ReadStatus st = read_line_pipe(hPipe, rx_buffer, line);
            if (st == ReadStatus::Eof) {
                std::cout << "[Aggregator] MetricsServer disconnected (EOF).\n";
                journal.log("SERVER", "0", "DISCONNECT", "EOF", "-");
                break;
            }
            if (st == ReadStatus::TooLong) {
                journal.log("SERVER", "0", "FRAME", "ERR:BAD_REQUEST", "TOO_LONG");
                if (!write_all_pipe(hPipe, "ERR;0;BAD_REQUEST\n")) {
                    break;
                }
                continue;
            }
            if (st == ReadStatus::Error) {
                if (!g_stop_requested.load()) {
                    const DWORD err = GetLastError();
                    std::cerr << "[Aggregator] ReadFile failed, error=" << err << '\n';
                    journal.log("SERVER", "0", "READ", "ERR:" + std::to_string(err), "-");
                }
                break;
            }

            bool should_shutdown = false;
            const std::string reply = engine.handle_frame(line, should_shutdown);
            if (!write_all_pipe(hPipe, reply)) {
                const DWORD err = GetLastError();
                std::cerr << "[Aggregator] WriteFile failed, error=" << err << '\n';
                journal.log("SERVER", "0", "WRITE", "ERR:" + std::to_string(err), "-");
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

    journal.log("-", "0", "STOP", "OK", std::to_string(pid));
    std::cout << "[Aggregator] Stopped cleanly. PID=" << pid << '\n';

    if (g_main_thread_handle != nullptr) {
        CloseHandle(g_main_thread_handle);
        g_main_thread_handle = nullptr;
    }
    return 0;
}