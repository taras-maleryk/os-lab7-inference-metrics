# ЛР № 7 — InferenceMetrics (Варіант 7)

Локальна багатопроцесна служба моніторингу AI-застосунків (дисципліна «Операційні системи», НУ «Львівська політехніка»).

- **Середовище:** Windows 10/11 (x64), C++17, MSVC (`cl /std:c++17 /EHsc /W4 /O2`), `Ws2_32.lib`, `Psapi.lib`.
- **IPC №1:** TCP loopback (`127.0.0.1:50707`, Winsock2) — клієнти ↔ `MetricsServer`.
- **IPC №2:** Windows Named Pipe (`\\.\pipe\Lab7InferenceMetrics`, `PIPE_ACCESS_DUPLEX | PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS`) — `MetricsServer` ↔ `Aggregator`.

## 1. Компоненти

| Компонент | Файл(и) | Відповідальний |
|---|---|---|
| `MetricsServer` | `src/server.cpp` | Всеволод |
| `MetricsClient` | `src/client.cpp` | Микола |
| `Aggregator` | `src/aggregator.cpp`, `tests/test_aggregator.cpp` | Тарас |
| Тести T1–T7 | `tests/load_test.cpp`, `journal.csv` | Олександр |

## 2. Зовнішній протокол (TCP loopback)

- Кодування: ASCII/UTF-8, розділювач `;`, завершення кадру `\n` (`\r` перед `\n` відкидається).
- Ліміти: `REQ` ≤ 512 Б, `RES`/`EVT` ≤ 4096 Б, до 1000 унікальних `event_id` (інакше `BUSY`).
- Один активний `REQ` на з’єднання (тайм-аут ≤ 10 с для `PROBE`); події `EVT` надходять асинхронно.

```text
REQ;<request_id>;<client_id>;<OP>;<arg1>;...
RES;<request_id>;OK;<data1>;...
RES;<request_id>;ERR;<error_code>
EVT;SLOW;<event_id>;<model>;<ms>
```

| Команда | Приклад `REQ` | Відповідь `RES` (успіх) | Правила |
|---|---|---|---|
| `HELLO` | `REQ;1;A;HELLO` | `RES;1;OK;CONNECTED` | Перший запит (`A`, `B`, `C`, `L1..L10`); дубль ID → `CONFLICT`. |
| `PROBE` | `REQ;2;A;PROBE;tok1` | `RES;2;OK;tok1` | Проходить через `MetricsServer` і `Aggregator`. |
| `OBS` | `REQ;3;A;OBS;E2;M1;300;40;OK` | `RES;3;OK;ACCEPTED` | `M1`/`M2`, `ms` 1..100000, `tokens` 0..100000, `OK`/`ERR`. При `OK` і `ms ≥ 300` → `EVT;SLOW`. |
| `STATS` | `REQ;4;A;STATS;M1` | `RES;4;OK;M1;total=3;ok=2;err=1;mean_ms=200;tokens=60` | Ціла частина середнього успішних (`NA`, якщо `ok=0`). |
| `SUB_ALERT` | `REQ;5;C;SUB_ALERT;ALL` | `RES;5;OK;SUBSCRIBED;ALL` | `M1`, `M2` або `ALL`. |
| `METRICS` | `REQ;6;L1;METRICS` | `RES;6;OK;pid=1234;cpu_ms=45;ram_kb=4820` | Для T7 (`GetProcessTimes`, `GetProcessMemoryInfo`). |
| `QUIT` | `REQ;7;A;QUIT` | `RES;7;OK;BYE` | Завершення сеансу. |

**Коди помилок (`ERR`):**
- `BAD_REQUEST` — помилка формату, діапазону або перевищення 512 Б.
- `UNKNOWN_OP` — невідома команда.
- `NOT_FOUND` — невідома модель у `STATS`.
- `CONFLICT` — повторний одночасний `client_id`.
- `BAD_STATE` — команда до `HELLO`.
- `DUPLICATE` — повторний `event_id`.
- `HELPER_ERROR` — відмова або тайм-аут `Aggregator`.
- `BUSY` — перевищено ліміт збережених записів.

## 3. Внутрішній протокол (Named Pipe)

Серіалізований обмін (1 запит → 1 відповідь, `;`, `\n`, до 512 Б):
- `PROBE;<req_id>;<client_id>;<token>` → `ACK;<req_id>;PROBE;<token>`
- `OBS;<req_id>;<client_id>;<id>;<model>;<ms>;<tokens>;<status>` → `ACK;<req_id>;OBS;NORMAL` або `ACK;<req_id>;OBS;SLOW;<id>;<model>;<ms>`
- `STATS;<req_id>;<client_id>;<model>` → `ACK;<req_id>;STATS;<model>;<total>;<ok>;<err>;<mean_ms>;<tokens>`
- `SHUTDOWN;<req_id>;<client_id>` → `ACK;<req_id>;SHUTDOWN;OK`
- Помилка: `ERR;<req_id>;<error_code>`

## 4. Вихідні файли

- `inference_metrics.csv`: `model,total,ok,err,mean_ms,tokens`
- `journal.csv` (`server_journal.csv`, `aggregator_journal.csv`): `timestamp,pid,role,client_id,request_id,operation,result,object_id`

## 5. Збирання та запуск

```bat
mkdir out 2>nul
cl /std:c++17 /EHsc /W4 /O2 src\aggregator.cpp /Fo:out\ /Fe:out\aggregator.exe
cl /std:c++17 /EHsc /W4 /O2 tests\test_aggregator.cpp /Fo:out\ /Fe:out\test_aggregator.exe
cl /std:c++17 /EHsc /W4 /O2 src\server.cpp Ws2_32.lib Psapi.lib /Fo:out\ /Fe:out\server.exe
cl /std:c++17 /EHsc /W4 /O2 src\client.cpp Ws2_32.lib /Fo:out\ /Fe:out\client.exe
cl /std:c++17 /EHsc /W4 /O2 tests\load_test.cpp Ws2_32.lib /Fo:out\ /Fe:out\load_test.exe
```

```bat
out\aggregator.exe
out\server.exe --port 50707
out\client.exe --port 50707 --id A
out\load_test.exe --port 50707 --clients 5
```

## 6. Тести T1–T7

- **T1:** 5 одночасних PID (`tasklist`) + `PROBE` від `A`, `B`, `C`.
- **T2:** контрольний сценарій варіанта 7 (`M1: 3,2,1,200,60`; `M2: 2,2,0,300,100`; 2 `EVT;SLOW`: `E2`, `E5`).
- **T3:** конкурентні `OBS` + `STATS`/`PROBE`.
- **T4:** валідація (`DUPLICATE`, `ms=-1`, невідома команда).
- **T5:** розрив клієнта без `QUIT` (`Ctrl+C`).
- **T6:** завершення `aggregator.exe` (`taskkill /F`) → `HELPER_ERROR`.
- **T7:** `N = 1, 5, 10` × 50 `PROBE`, RTT, `S/T`, CPU/RAM через `METRICS`.
