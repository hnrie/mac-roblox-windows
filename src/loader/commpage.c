#include "common.h"
#include "functions.h"

#define COMMPAGE 0x7FFFFFE00000ull
static double g_cpu_clock_hz;
static LARGE_INTEGER g_counter_frequency;
static uint64_t nsbase, nsfloor, qpcfloor;
static uint32_t tscscale;
static SRWLOCK clocklock = SRWLOCK_INIT;

static uint64_t tscns(uint64_t tsc) {
    return (uint64_t)(((unsigned __int128)tsc * tscscale) >> 32);
}

static uint64_t qpcns(LARGE_INTEGER counter) {
    return (uint64_t)((double)counter.QuadPart * 1e9 / (double)g_counter_frequency.QuadPart);
}

static uint64_t clocknow(void) {
    uint64_t base = __atomic_load_n(&nsbase, __ATOMIC_ACQUIRE);
    return base + tscns(__builtin_ia32_rdtsc());
}

static void keeptime(void) {
    AcquireSRWLockExclusive(&clocklock);
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    uint64_t now = clocknow(), real = qpcns(counter);
    if (now + 10000000 < nsfloor) {
        uint64_t base = nsbase + (nsfloor - now) + (real - qpcfloor);
        volatile uint32_t *generation = (volatile uint32_t *)(COMMPAGE + 0x68);
        uint32_t next = *generation + 1;
        *generation = 0;
        MemoryBarrier();
        *(volatile uint64_t *)(COMMPAGE + 0x60) = base;
        MemoryBarrier();
        *generation = next ? next : 1;
        __atomic_store_n(&nsbase, base, __ATOMIC_RELEASE);
        LOG_INFO("commpage: the processor clock restarted, time carries on");
    }
    now = clocknow();
    if (now > nsfloor) {
        __atomic_store_n(&nsfloor, now, __ATOMIC_RELAXED);
        qpcfloor = real;
    }
    ReleaseSRWLockExclusive(&clocklock);
}

uint64_t mach_time_now(void) {
    if (__atomic_load_n(&tscscale, __ATOMIC_ACQUIRE)) {
        uint64_t now = clocknow();
        if (now + 10000000 < __atomic_load_n(&nsfloor, __ATOMIC_RELAXED)) {
            keeptime();
            now = clocknow();
        }
        return now;
    }
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return qpcns(counter);
}

static uint64_t readclocks(LARGE_INTEGER *counter) {
    uint64_t tsc = 0, best = ~0ull;
    for (int i = 0; i < 32; i++) {
        LARGE_INTEGER before, after;
        QueryPerformanceCounter(&before);
        uint64_t value = __builtin_ia32_rdtsc();
        QueryPerformanceCounter(&after);
        if ((uint64_t)(after.QuadPart - before.QuadPart) < best) {
            best = (uint64_t)(after.QuadPart - before.QuadPart);
            tsc = value;
            *counter = after;
        }
    }
    return tsc;
}

static void measure_cpu_clock(void) {
    QueryPerformanceFrequency(&g_counter_frequency);
    LARGE_INTEGER before = {0}, after = {0};
    uint64_t started = readclocks(&before);
    Sleep(10);
    uint64_t later = readclocks(&after);
    g_cpu_clock_hz =
        (double)(later - started) * (double)g_counter_frequency.QuadPart / (double)(after.QuadPart - before.QuadPart);
}

static DWORD WINAPI commpage_clock_thread(LPVOID context) {
    volatile uint64_t *time_data = (volatile uint64_t *)((uint8_t *)context + 0xD0);
    for (;; Sleep(250)) {
        keeptime();
        FILETIME file_time;
        GetSystemTimePreciseAsFileTime(&file_time);
        uint64_t tick = mach_time_now();
        uint64_t now = (((uint64_t)file_time.dwHighDateTime << 32) | file_time.dwLowDateTime) - 116444736000000000ull,
                 fraction = now % 10000000;
        time_data[0] = 0;
        MemoryBarrier();
        time_data[1] = now / 10000000;
        time_data[2] = (uint64_t)(((unsigned __int128)fraction << 64) / 10000000);
        time_data[3] = 18446744073ull;
        time_data[4] = 1000000000ull;
        MemoryBarrier();
        time_data[0] = tick;
    }
    return 0;
}

void map_commpage(const char *template_path) {
    measure_cpu_clock();
    uint8_t *commpage = VirtualAlloc((void *)COMMPAGE, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (commpage != (uint8_t *)COMMPAGE) {
        stop_with_error("cannot map the commpage at %#llx (%lu)", COMMPAGE, GetLastError());
    }
    FILE *file = fopen(template_path, "rb");
    if (!file || fread(commpage, 1, 4096, file) != 4096) {
        stop_with_error("cannot read commpage template %s", template_path);
    }
    fclose(file);
    SYSTEM_INFO system_info;
    GetSystemInfo(&system_info);
    MEMORYSTATUSEX memory_status = {sizeof memory_status};
    GlobalMemoryStatusEx(&memory_status);
    uint8_t ncpu = (uint8_t)system_info.dwNumberOfProcessors;
    {
        unsigned cpuid_a, cpuid_b, x, cpuid_d;
        __asm__ volatile("cpuid" : "=a"(cpuid_a), "=b"(cpuid_b), "=c"(x), "=d"(cpuid_d) : "a"(7), "c"(0));
        uint64_t *capabilities = (uint64_t *)(commpage + 0x10);
        *capabilities &= (1ull << 38) - 1;
        if (!(cpuid_b >> 19 & 1)) {
            *capabilities &= ~(1ull << 34);
        }
        if (!(cpuid_b >> 18 & 1)) {
            *capabilities &= ~(1ull << 35);
        }
        if (!(cpuid_b >> 5 & 1) || !(cpuid_b >> 8 & 1) || !IsProcessorFeaturePresent(22)) {
            stop_with_error(
                "this PC's processor is too old: Intel 4th generation (2013) or AMD Ryzen, or newer, is needed");
        }
    }
    commpage[0x12] = ncpu;
    commpage[0x22] = ncpu;
    commpage[0x34] = commpage[0x35] = commpage[0x36] = ncpu;
    *(uint64_t *)(commpage + 0x38) = memory_status.ullTotalPhys;

    uint32_t scale = (uint32_t)(1e9 * 4294967296.0 / g_cpu_clock_hz);
    *(uint64_t *)(commpage + 0x50) = 0;
    *(uint32_t *)(commpage + 0x58) = scale;
    *(uint32_t *)(commpage + 0x5C) = 0;
    *(uint64_t *)(commpage + 0x60) = 0;
    *(uint32_t *)(commpage + 0x68) = 1;
    *(uint32_t *)(commpage + 0x6C) = 0;
    __atomic_store_n(&tscscale, scale, __ATOMIC_RELEASE);
    keeptime();
    *(uint64_t *)(commpage + 0x80) = mach_time_now();
    commpage[0x88] = 0;
    *(uint64_t *)(commpage + 0xC0) = 0;
    memset(commpage + 0xD0, 0, 40);
    FILETIME file_time;
    GetSystemTimePreciseAsFileTime(&file_time);
    uint64_t unix_us =
        ((((uint64_t)file_time.dwHighDateTime << 32) | file_time.dwLowDateTime) - 116444736000000000ull) / 10;
    *(uint64_t *)(commpage + 0xC8) = unix_us - GetTickCount64() * 1000;
    CloseHandle(CreateThread(NULL, 0x10000, commpage_clock_thread, commpage, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL));
    LOG_INFO("commpage mapped: %u cpus, %llu MB, TSC %.3f GHz", ncpu,
             (unsigned long long)(memory_status.ullTotalPhys >> 20), g_cpu_clock_hz / 1e9);
}
