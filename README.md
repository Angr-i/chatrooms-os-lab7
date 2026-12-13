# ChatRooms — ЛР №7 «Організація взаємодії між процесами. Проєкт»

Варіант 6: **локальні кімнати чату ChatRooms**. ОС: **Windows 10/11**, мова C++17, нативні Win32 API.

Повідомлення та події присутності приходять клієнтам одразу (push), без опитування. Є дві кімнати, `study` і `dev`, та історія повідомлень.

## Процеси та IPC

```
 client A ─┐                        ┌──────────────────────┐
 client B ─┼── TCP 127.0.0.1:50707 ─┤  ChatServer          │── command pipe ──▶ ┌────────────────┐
 client C ─┘   (IPC 1, Winsock)     │  server.exe          │                    │ HistoryService │
                                    │  стан кімнат, ID     │◀── reply pipe ──── │ history.exe    │
                                    └──────────────────────┘   (IPC 2,          └───────┬────────┘
                                                                CreatePipe ×2)          ▼
                                                                              data/history.csv
```

| Процес | Роль |
|---|---|
| `server.exe` | ChatServer. Єдиний власник стану: прив'язки `client_id`, членство в кімнатах, прийняті `msg_id`. Кожне з'єднання обслуговує окремий потік. |
| `client.exe` | Клієнт. Запускається як A, B, C (окремі PID); ще має режими сценарію і тесту навантаження. |
| `history.exe` | HistoryService. Його запускає сервер; stdin і stdout помічника — кінці двох анонімних каналів. Зберігає повідомлення в `history.csv` і повертає історію кімнати. |

## Збирання

Потрібен g++ (MSYS2 UCRT64) або Visual Studio 2022/2026 з Windows SDK.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

Альтернатива — CMake з Visual Studio:

```powershell
cmake -S . -B build-msvc -G "Visual Studio 18 2026" -A x64
cmake --build build-msvc --config Release
```

`server.exe` шукає `history.exe` у своєму каталозі.

## Запуск

Кожен процес — в окремому терміналі, з кореня проєкту:

```powershell
.\build\server.exe --port 50707
.\build\client.exe --port 50707 --id A
.\build\client.exe --port 50707 --id B
.\build\client.exe --port 50707 --id C
```

Команди клієнта: `JOIN study`, `LEAVE study`, `SEND M1 study Hello`, `HISTORY study`, `PROBE t1`, `SRVSTAT`, `QUIT`. Для перевірки сервера є ще `RAW <рядок протоколу>` — надсилає рядок як є.
Команди консолі сервера: `state` — показати стан, `quit` або Ctrl+C — коректне завершення (сервер надсилає HistoryService команду END і чекає на код завершення).

Параметри: `server [--port N] [--data data] [--logs logs] [--quiet]`, `client --id ID [--port N] [--script file] [--logs logs] [--wait-server ms]`, `client --bench N [--count 50] [--out file.csv]`.

## Контракт комунікації (клієнт ↔ сервер, TCP)

Рядки UTF-8 з роздільником `;`, кожен закінчується LF; CR перед LF відкидається. Поля не містять `;`, CR і LF.

```
REQ;<request_id>;<client_id>;<OP>;<arg1>;...
RES;<request_id>;OK;<data1>;...
RES;<request_id>;ERR;<error_code>
EVT;<event_type>;<data1>;...
```

| Правило | Значення |
|---|---|
| `request_id` | Додатне ціле, унікальне в межах з'єднання. RES повторює ID; повторний ID → `BAD_REQUEST`. EVT не є відповіддю на запит. |
| `client_id` | `A`, `B`, `C` або `L1`…`L10`. Перший запит — `HELLO`; ID одночасно може бути прив'язаний лише до одного з'єднання (`DUPLICATE`). Далі `client_id` у кожному REQ має збігатися з прив'язаним (`BAD_REQUEST`). Це логічна мітка, а не автентифікація. |
| Розмір | Запит — до 512 байтів включно з LF: довший кадр → `RES;0;ERR;BAD_REQUEST` і розрив з'єднання. Відповідь або подія — до 4096 байтів. |
| Незавершені запити | Не більше одного незавершеного REQ на з'єднання; EVT можуть надійти між будь-якими відповідями. |
| Тайм-аут | Клієнт чекає відповіді до 10 с. Після тайм-ауту результат невідомий і запит автоматично не повторюється. |
| Ліміти | Кімнати `study`, `dev`. Не більше 20 учасників у кімнаті і 20 повідомлень історії в кімнаті (`BUSY`). Текст — 1…80 символів (не більше 160 байтів UTF-8), без `;` `,` `\|`. `msg_id` — `[A-Za-z0-9_-]{1,32}`. |

| Операція | Відповідь OK | Помилки | Подія іншим |
|---|---|---|---|
| `HELLO` | `RES;id;OK;<client>;<server_pid>` | `BAD_REQUEST`, `DUPLICATE`, `BAD_STATE` (повторний HELLO) | — |
| `PROBE token` | `RES;id;OK;token` — token пройшов через сервер і HistoryService | `BAD_REQUEST`, `HELPER_ERROR` | — |
| `JOIN room` | `RES;id;OK;room;<учасники через кому>` | `NOT_FOUND`, `DUPLICATE` (уже учасник), `BUSY` | `EVT;JOIN;room;client` |
| `LEAVE room` | `RES;id;OK;room` | `NOT_FOUND`, `CONFLICT` (не учасник) | `EVT;LEAVE;room;client` |
| `SEND id room text` | `RES;id;OK;msg_id` — після ACK від HistoryService | `BAD_REQUEST`, `NOT_FOUND`, `CONFLICT`, `DUPLICATE`, `BUSY`, `HELPER_ERROR` | `EVT;MESSAGE;room;msg_id;client;text` |
| `HISTORY room` | `RES;id;OK;room;M1\|A\|Hello,M2\|B\|Reply` (у порядку збереження) | `NOT_FOUND`, `CONFLICT`, `HELPER_ERROR` | — |
| `SRVSTAT` | `RES;id;OK;<cpu_ms>;<working_set_kb>;<cycles>` — діагностика сервера для T7 | — | — |
| `QUIT` | `RES;id;OK;BYE`, після чого з'єднання закривається | — | `EVT;LEAVE` для кожної кімнати клієнта |

Запит без HELLO → `BAD_STATE`; невідома операція → `UNKNOWN_OP`; неправильна кількість аргументів → `BAD_REQUEST`. Неуспішна операція не змінює стан.

Розрив з'єднання без QUIT: сервер звільняє `client_id`, вилучає членство й надсилає `EVT;LEAVE` іншим учасникам. Повторне підключення членства не відновлює.

## Внутрішній протокол (сервер ↔ HistoryService, два анонімні канали)

| Від сервера | Відповідь помічника |
|---|---|
| — (після старту) | `READY;<pid>` |
| `PROBE;<seq>;<token>` | `ACK;<seq>;<token>` |
| `SAVE;<seq>;<msg_id>;<room>;<client>;<text>` | `ACK;<seq>;<номер запису>` — лише після `fputs` + `fflush`; або `NAK;<seq>;<код>` |
| `GET;<seq>;<room>` | `HIST;<seq>;<msg_id>\|<client>\|<text>,...` |
| `END` | помічник завершується з кодом 0 (так само при EOF каналу команд) |

## Синхронізація та помилки

- Спільний стан сервера захищає `g_state_mu`. Під час введення-виведення (сокети, канал) цей mutex не утримується.
- Кожен сокет має свій `write_mu`: RES та EVT з різних потоків не перемішуються в одному TCP-потоці.
- Обмін із HistoryService серіалізований (`call_mu`). Відповіді читає окремий потік-читач каналу і передає їх через `condition_variable` за номером `seq`.
- `g_send_order_mu` робить SEND однією послідовною дією: перевірка й резерв ID → SAVE → ACK → розсилка. Тому порядок `EVT;MESSAGE` збігається з порядком у `history.csv`.
- HistoryService завершився (EOF, помилка `WriteFile`/`ReadFile`, тайм-аут 10 с) → `PROBE`, `SEND` і `HISTORY` повертають `HELPER_ERROR`. `JOIN` і `LEAVE` працюють далі. Автоматичного перезапуску немає.
- Повільний одержувач: запис довший за 2 с (`SO_SNDTIMEO`) → від'єднання із записом у журнал. Неактивний сеанс помилкою не вважається.
- Сокети створюються з `WSA_FLAG_NO_HANDLE_INHERIT`, а помічник запускається раніше, ніж з'являються сокети. Кінці каналів, що залишаються в сервері, неуспадковувані (`SetHandleInformation`).

## Журнали та результати

- `data/history.csv` — результат варіанта: `seq,msg_id,room,client,text,time`.
- `logs/journal_<role>[_<id>]_<pid>.csv` — окремий журнал кожного процесу з полями `time,pid,role,client_id,request_or_event,operation,result,object_id`. Тестовий скрипт об'єднує їх у `journal.csv`.
- `logs/history_stderr.log` — діагностика HistoryService.

## Тести

```powershell
powershell -ExecutionPolicy Bypass -File tests\run_tests.ps1       # T1–T6 → results\tests\
powershell -ExecutionPolicy Bypass -File tests\bench.ps1 -Repeat 10 # T7 → results\bench\
```

Сценарії клієнтів лежать у `tests/scenarios/`. Кроки узгоджуються подіями протоколу (`WAIT_EVT`) та іменованими подіями тестового сценарію (`SIGNAL`/`WAIT_SIG`), а не довільними sleep. Іменовані події потрібні тільки тестам; застосунок не передає ними даних.

| Тест | Що перевіряє |
|---|---|
| T1 | A, B, C одночасно; PROBE кожного проходить TCP → сервер → pipe → HistoryService; видно 5 PID, PPID помічника дорівнює PID сервера |
| T2 | Контрольний сценарій варіанта; `history.csv` містить рівно M1, M2, M3 |
| T3 | A і B надсилають майже одночасно; порядок подій у C = HISTORY = `history.csv` |
| T4 | Невідома операція, неіснуюча кімната, повторні ID, текст > 80, кадр > 512, повторний HELLO, зайнятий ID → ERR, сеанси працюють |
| T5 | Клієнт B завершено без QUIT → сервер звільняє ресурси, A і C отримують `EVT;LEAVE` |
| T6 | HistoryService завершено → `HELPER_ERROR` без зависання, сервер завершується коректно |
| T7 | N = 1, 5, 10 з'єднань × 50 PROBE: RTT, пропускна здатність, CPU і RAM сервера |

## Структура

```
src/common/   protocol.*  net.*  journal.*  sysstat.hpp  console.hpp
src/server/   server.cpp  helper_link.*
src/client/   client.cpp  connection.*  bench.*
src/history/  history.cpp
tests/        run_tests.ps1  bench.ps1  scenarios/
docs/         звіт
```

## Розподіл ролей (група ПЗ-23)

| Учасник | Компоненти |
|---|---|
| Синій А. С. | `src/server/*` — з'єднання, стан, синхронізація, маршрутизація; вимірювання CPU і RAM (`sysstat.hpp`, `SRVSTAT`) |
| Маїк Н. Ю. | `src/client/*`, `src/common/protocol.*`, `net.*` — протокол, команди, події; тест навантаження T7 |
| Булик Р. Ю. | `src/history/*`, `src/common/journal.*`, `tests/` — HistoryService, журналювання, тести T1–T6 |
