#include "autoqa/ProcessMemory.h"

#include <stdexcept>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2 // K32GetProcessMemoryInfo, in kernel32 since Windows 7
#endif
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#else
#include <cstdio>
#include <unistd.h>
#endif

namespace autoqa
{
uint64_t residentBytes()
{
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc;
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
        throw std::runtime_error("K32GetProcessMemoryInfo failed (error " + std::to_string(GetLastError()) + ")");
    return static_cast<uint64_t>(pmc.WorkingSetSize);
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    const kern_return_t kr =
        task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count);
    if (kr != KERN_SUCCESS)
        throw std::runtime_error("task_info(MACH_TASK_BASIC_INFO) failed (" + std::to_string(kr) + ")");
    return static_cast<uint64_t>(info.resident_size);
#else
    std::FILE* f = std::fopen("/proc/self/statm", "r");
    if (!f)
        throw std::runtime_error("cannot open /proc/self/statm");
    unsigned long long size = 0, resident = 0;
    const int n = std::fscanf(f, "%llu %llu", &size, &resident);
    std::fclose(f);
    if (n != 2)
        throw std::runtime_error("cannot parse /proc/self/statm");
    return static_cast<uint64_t>(resident) * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
#endif
}
} // namespace autoqa
