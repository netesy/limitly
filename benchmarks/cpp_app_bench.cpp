#include <iostream>
#include <vector>
#include <algorithm>
#include <chrono>
#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

static double get_time_ms() {
    auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(now.time_since_epoch()).count();
}

static long get_rss_kb() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return (long)(pmc.PeakWorkingSetSize / 1024);
    return 0;
#else
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    return usage.ru_maxrss;
#endif
}

int main() {
    int N = 1000000;
    std::vector<long> data(N);

    double t0 = get_time_ms();

    // 1. Generate pseudo-random numbers
    long seed = 12345;
    for (int i = 0; i < N; i++) {
        seed = (seed * 1103515245 + 12345) & 0x7fffffff;
        data[i] = seed % 1000000;
    }

    // 2. std::sort
    std::sort(data.begin(), data.end());

    // 3. Compute reduction hash
    long hash = 0;
    for (int i = 0; i < N; i++) {
        hash = (hash * 31 + data[i]) & 0x7fffffffffffffffL;
    }

    double t1 = get_time_ms();
    long rss = get_rss_kb();

    std::cout << "CPP_APP_RUNTIME_MS=" << (t1 - t0) << "\n";
    std::cout << "CPP_APP_HASH=" << hash << "\n";
    std::cout << "CPP_APP_RSS_KB=" << rss << "\n";

    return 0;
}
