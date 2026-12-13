// Діагностика власного процесу: процесорний час (user + kernel) і резидентна пам'ять (Working Set).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

namespace sysstat {

// Сумарний процесорний час процесу в мілісекундах (FILETIME рахує інтервали по 100 нс).
inline double process_cpu_ms() {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1.0;
    auto to_u64 = [](const FILETIME& ft) {
        return (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    };
    return static_cast<double>(to_u64(kernel) + to_u64(user)) / 10000.0;
}

// Кількість тактів CPU, використаних потоками процесу. GetProcessTimes оновлюється з кроком
// системного таймера (~15,6 мс), тому для коротких серій додатково фіксуємо точний лічильник тактів.
inline unsigned long long process_cycles() {
    ULONG64 cycles = 0;
    if (!QueryProcessCycleTime(GetCurrentProcess(), &cycles)) return 0;
    return static_cast<unsigned long long>(cycles);
}

// Поточний Working Set процесу в КБ (аналог VmRSS у Linux).
inline unsigned long long working_set_kb() {
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) return 0;
    return static_cast<unsigned long long>(pmc.WorkingSetSize) / 1024ULL;
}

}  // namespace sysstat
