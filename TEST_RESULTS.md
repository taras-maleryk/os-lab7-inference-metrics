# Результати тестування ЛР №7

Перевірка локального проєкту InferenceMetrics, варіант 7. Дата прогону: 10.12.2026.

## Комплект і збірка

ZIP від команди містив README, Aggregator, клієнт і тест Aggregator. У ньому не було `src/server.cpp` та `tests/load_test.cpp`, тому серверне джерело взято з відкритого [PR #3, гілка `feat/server`](https://github.com/taras-maleryk/os-lab7-inference-metrics/pull/3), а для T7 додано тестовий клієнт. PR залишився відкритим; цей локальний прогін нічого не зливав і не надсилав на GitHub.

Зібрані `aggregator.exe`, `server.exe`, `client.exe`, `test_aggregator.exe` і `load_test.exe` для Windows x64 компілятором MSVC 19.44.35219 з C++17, `/EHsc /W4 /O2`. Збірка пройшла без попереджень.

## Перевірки T1–T6

Усі сценарії пройшли.

| Тест | Результат |
|---|---|
| T1 — IPC | Aggregator, сервер і три окремі процеси клієнта отримали п’ять PID; A, B і C отримали свої токени у відповідях PROBE. |
| T2 — сценарій | M1: `total=3, ok=2, err=1, mean_ms=200, tokens=60`; M2: `total=2, ok=2, err=0, mean_ms=300, tokens=100`. Клієнт C отримав рівно E2 і E5 як SLOW. |
| T3 — паралельність | A і B одночасно виконали PROBE, а C запитав STATS; усі отримали відповідні відповіді. |
| T4 — помилки | Повтор E2 дав DUPLICATE, `ms=-1` — BAD_REQUEST, невідома команда — UNKNOWN_OP, модель M9 — NOT_FOUND. Сеанс після цього залишився працездатним. |
| T5 — розрив | Клієнт B закрито без QUIT. Сервер зафіксував EOF, звільнив ID B; нове з’єднання B і клієнт C продовжили роботу. |
| T6 — Aggregator | Після завершення helper сервер повернув HELPER_ERROR за 7 мс. Повторний запуск Aggregator відновив обробку PROBE. Сервер і helper завершилися штатно. |

Оригінальний `test_aggregator.exe` завершився з кодом 0: **16 із 16 PASS**, включно з перевіркою фрагментованого запису в Named Pipe, сценарієм варіанта 7, валідацією та SHUTDOWN.

## T7 — продуктивність

Для кожного N запущено нові процеси сервера й Aggregator із чистим станом статистики. Кожне з’єднання послідовно виконало 50 PROBE. В усіх серіях E=0. Час CPU — різниця user+kernel `GetProcessTimes` за серію; RAM — Working Set після серії.

| N | S/E | T, с | Середній RTT, мс | S/T, зап./с | ΔCPU, мс | RAM, КіБ |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 50/0 | 0,030931 | 0,615 | 1 616,480 | 15 | 5 028 |
| 5 | 250/0 | 0,029159 | 0,550 | 8 573,594 | 31 | 5 136 |
| 10 | 500/0 | 0,052399 | 0,996 | 9 542,258 | 47 | 5 292 |

Це короткі локальні серії на одному комп’ютері; значення CPU і RAM слід подавати як виміряні результати цього прогону, без висновків про стабільну перевагу одного N. Тестування виконано на Windows x64, 12th Gen Intel Core i5-12450H, 12 логічних процесорах і 15,7 ГіБ фізичної пам’яті.

## Артефакти та повторний запуск

- `out/aggregator-baseline-native-test/test.stdout.txt` — вивід усіх 16 перевірок Aggregator.
- `out/team-checks/verification.txt` — результати інтеграційних T1–T6.
- `out/team-checks/journal.csv` — об’єднаний журнал сервера й Aggregator, відсортований за часом.
- `out/t7/table19.csv` — вимірювання для таблиці 19; окремі журнали та CSV лежать у `out/t7/N1`, `out/t7/N5`, `out/t7/N10`.

У корені проєкту запускаються команди:

```powershell
powershell -ExecutionPolicy Bypass -File tests\run_team_checks.ps1
powershell -ExecutionPolicy Bypass -File tests\run_t7.ps1
```

Потрібні Windows x64, MSVC з Windows SDK та доступ до localhost TCP і Windows Named Pipe. `out/` уже ігнорується Git.
