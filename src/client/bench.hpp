#pragma once
#include <string>

// Тест навантаження T7: N з'єднань L1..LN, кожне — count послідовних PROBE.
int run_bench(int port, int n, int count, const std::string& out_csv, int retry_ms);
