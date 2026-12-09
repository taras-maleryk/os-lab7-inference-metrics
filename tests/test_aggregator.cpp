#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <iostream>
#include <string>

namespace {

    constexpr const wchar_t* kDefaultPipeName = L"\\\\.\\pipe\\Lab7InferenceMetrics";

    bool write_all(HANDLE h, const std::string& data) {
        const char* ptr = data.data();
        size_t remaining = data.size();
        while (remaining > 0) {
            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(remaining > 4096 ? 4096 : remaining);
            if (!WriteFile(h, ptr, chunk, &written, nullptr) || written == 0) {
                return false;
            }
            ptr += written;
            remaining -= written;
        }
        return true;
    }

    bool read_line(HANDLE h, std::string& rx, std::string& out_line) {
        while (true) {
            const size_t pos = rx.find('\n');
            if (pos != std::string::npos) {
                out_line = rx.substr(0, pos);
                if (!out_line.empty() && out_line.back() == '\r') {
                    out_line.pop_back();
                }
                rx.erase(0, pos + 1);
                return true;
            }
            char buf[512];
            DWORD got = 0;
            if (!ReadFile(h, buf, sizeof(buf), &got, nullptr) || got == 0) {
                return false;
            }
            rx.append(buf, got);
        }
    }

    bool expect_reply(HANDLE h,
        std::string& rx,
        const std::string& req,
        const std::string& expected,
        bool split_write = false) {
        if (split_write && req.size() > 6) {
            // Перевірка обробки часткової передачі (фрагментації) в потоковому каналі.
            const std::string part1 = req.substr(0, 6);
            const std::string part2 = req.substr(6);
            if (!write_all(h, part1)) {
                std::cerr << "[FAIL] write part1 failed for: " << req;
                return false;
            }
            Sleep(20);
            if (!write_all(h, part2)) {
                std::cerr << "[FAIL] write part2 failed for: " << req;
                return false;
            }
        }
        else {
            if (!write_all(h, req)) {
                std::cerr << "[FAIL] write failed for: " << req;
                return false;
            }
        }

        std::string actual;
        if (!read_line(h, rx, actual)) {
            std::cerr << "[FAIL] read failed for: " << req;
            return false;
        }

        if (actual != expected) {
            std::cerr << "[FAIL] Request : " << req
                << "       Expected: " << expected << '\n'
                << "       Actual  : " << actual << '\n';
            return false;
        }
        std::cout << "[PASS] " << expected << '\n';
        return true;
    }

} // namespace

int main() {
    if (!WaitNamedPipeW(kDefaultPipeName, 5000)) {
        std::cerr << "Cannot find pipe (start aggregator.exe first). Error="
            << GetLastError() << '\n';
        return 1;
    }

    HANDLE hPipe = CreateFileW(
        kDefaultPipeName,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);

    if (hPipe == INVALID_HANDLE_VALUE) {
        std::cerr << "CreateFileW failed. Error=" << GetLastError() << '\n';
        return 1;
    }

    std::string rx;
    bool all_ok = true;

    // 0. Початковий STATS без OK -> mean_ms має бути NA (табл. 29)
    all_ok &= expect_reply(hPipe, rx, "STATS;1;A;M1\n", "ACK;1;STATS;M1;0;0;0;NA;0");

    // 1. T1 / PROBE (включно з перевіркою часткового запису)
    all_ok &= expect_reply(hPipe, rx, "PROBE;2;A;tok_alpha\n", "ACK;2;PROBE;tok_alpha", true);

    // 2. T2 Контрольний сценарій Варіанта 7 (InferenceMetrics)
    all_ok &= expect_reply(hPipe, rx, "OBS;3;A;E1;M1;100;20;OK\n", "ACK;3;OBS;NORMAL");
    all_ok &= expect_reply(hPipe, rx, "OBS;4;A;E2;M1;300;40;OK\n", "ACK;4;OBS;SLOW;E2;M1;300");
    all_ok &= expect_reply(hPipe, rx, "OBS;5;B;E3;M1;500;0;ERR\n", "ACK;5;OBS;NORMAL");
    all_ok &= expect_reply(hPipe, rx, "OBS;6;B;E5;M2;400;70;OK\n", "ACK;6;OBS;SLOW;E5;M2;400");
    all_ok &= expect_reply(hPipe, rx, "OBS;7;C;E4;M2;200;30;OK\n", "ACK;7;OBS;NORMAL");

    // 3. Перевірка STATS після всіх ACK
    all_ok &= expect_reply(hPipe, rx, "STATS;8;A;M1\n", "ACK;8;STATS;M1;3;2;1;200;60");
    all_ok &= expect_reply(hPipe, rx, "STATS;9;A;M2\n", "ACK;9;STATS;M2;2;2;0;300;100");

    // 4. T4 Валідація: дублікат, від'ємний ms, невідома команда, невідома модель
    all_ok &= expect_reply(hPipe, rx, "OBS;10;A;E2;M1;300;40;OK\n", "ERR;10;DUPLICATE");
    all_ok &= expect_reply(hPipe, rx, "OBS;11;A;E6;M1;-1;10;OK\n", "ERR;11;BAD_REQUEST");
    all_ok &= expect_reply(hPipe, rx, "FOOBAR;12;A;X\n", "ERR;12;UNKNOWN_OP");
    all_ok &= expect_reply(hPipe, rx, "STATS;13;A;M9\n", "ERR;13;NOT_FOUND");

    // 5. Підсумки не змінилися після помилкових запитів
    all_ok &= expect_reply(hPipe, rx, "STATS;14;A;M1\n", "ACK;14;STATS;M1;3;2;1;200;60");
    all_ok &= expect_reply(hPipe, rx, "STATS;15;A;M2\n", "ACK;15;STATS;M2;2;2;0;300;100");

    // 6. Коректне завершення помічника
    all_ok &= expect_reply(hPipe, rx, "SHUTDOWN;16;SERVER\n", "ACK;16;SHUTDOWN;OK");

    CloseHandle(hPipe);

    if (all_ok) {
        std::cout << "\nALL TESTS PASSED. Check inference_metrics.csv and aggregator_journal.csv.\n";
        return 0;
    }
    std::cerr << "\nSOME TESTS FAILED.\n";
    return 2;
}