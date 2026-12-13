// QA only (finding F9). See qa_stallwatch.h.

#include "qa_stallwatch.h"

#include <chrono>

#if !defined(_WIN32)

namespace qa_stall
{
void start(const char*) {}
void stop() {}
int begin(const char*) { return -1; }
void end(int) {}
void note(const char*) {}
void nameThread(const char*) {}
double seconds()
{
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}
unsigned long threadId() { return 0; }
bool raisePrioritiesNow() { return true; }
void setConnectionPriorities(int) {}
} // namespace qa_stall

#else

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2 // the K32* functions, in kernel32 since Windows 7
#endif
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace qa_stall
{
namespace
{
// ---- time ---------------------------------------------------------------------------

LONGLONG qpcNow()
{
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return v.QuadPart;
}
struct Clock
{
    LONGLONG freq;
    LONGLONG t0;
    Clock()
    {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
        t0 = qpcNow();
    }
};
const Clock& clock0()
{
    static const Clock c;
    return c;
}
// Ticks to microseconds.
long long us(LONGLONG ticks) { return static_cast<long long>(ticks * 1000000 / clock0().freq); }

// ---- formatting without the C runtime -----------------------------------------------
// The watchdogs write while other threads are suspended, possibly inside the runtime's
// own locks, so nothing here allocates or takes a lock.

struct Buf
{
    char* p;
    size_t cap;
    size_t n = 0;
    Buf(char* storage, size_t capacity) : p(storage), cap(capacity) {}
    void ch(char c)
    {
        if (n < cap)
            p[n++] = c;
    }
    void s(const char* t)
    {
        while (*t)
            ch(*t++);
    }
    void u(unsigned long long v)
    {
        char tmp[24];
        int i = 0;
        do
        {
            tmp[i++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v);
        while (i)
            ch(tmp[--i]);
    }
    void i(long long v)
    {
        if (v < 0)
        {
            ch('-');
            u(0ull - static_cast<unsigned long long>(v));
        }
        else
            u(static_cast<unsigned long long>(v));
    }
    void x(unsigned long long v)
    {
        char tmp[20];
        int i = 0;
        do
        {
            tmp[i++] = "0123456789abcdef"[v & 15];
            v >>= 4;
        } while (v);
        while (i)
            ch(tmp[--i]);
    }
    // v / 10^decimals with that many decimals, right-aligned to `width`.
    void fixed(long long v, int decimals, int width = 0)
    {
        char tmp[32];
        int i = 0;
        const bool neg = v < 0;
        unsigned long long a = neg ? 0ull - static_cast<unsigned long long>(v) : static_cast<unsigned long long>(v);
        for (int d = 0; d < decimals; d++)
        {
            tmp[i++] = static_cast<char>('0' + a % 10);
            a /= 10;
        }
        if (decimals)
            tmp[i++] = '.';
        do
        {
            tmp[i++] = static_cast<char>('0' + a % 10);
            a /= 10;
        } while (a);
        if (neg)
            tmp[i++] = '-';
        for (int pad = i; pad < width; pad++)
            ch(' ');
        while (i)
            ch(tmp[--i]);
    }
    void ms(LONGLONG ticks) { fixed(us(ticks) / 100, 1); } // milliseconds, one decimal
    void kv(const char* key, unsigned long long v)
    {
        ch(' ');
        s(key);
        ch('=');
        u(v);
    }
};

std::atomic<HANDLE> g_file{INVALID_HANDLE_VALUE};
std::atomic<bool> g_running{false};
// The experiment's state: 0 while the process has the priority it was launched with, 1
// while the watch has set it to Normal (class, I/O priority and memory priority).
std::atomic<int> g_mode{0};

const char* modeName(int v) { return v == 1 ? "normal" : "launched"; }

// "[  123.4567 t1234] "
void stamp(Buf& b)
{
    const LONGLONG t = qpcNow() - clock0().t0;
    b.ch('[');
    b.fixed(static_cast<long long>(t * 10000 / clock0().freq), 4, 10);
    b.s(" t");
    b.u(GetCurrentThreadId());
    b.s("] ");
}
// The file is opened for appending only, so each WriteFile lands whole at the end and the
// writers need no lock of their own.
void out(const Buf& b)
{
    const HANDLE f = g_file.load();
    if (f == INVALID_HANDLE_VALUE)
        return;
    DWORD written;
    WriteFile(f, b.p, static_cast<DWORD>(b.n), &written, nullptr);
}
void utc(Buf& b)
{
    SYSTEMTIME st;
    GetSystemTime(&st);
    b.s(" utc=");
    const auto two = [&b](unsigned v) {
        b.ch(static_cast<char>('0' + v / 10 % 10));
        b.ch(static_cast<char>('0' + v % 10));
    };
    two(st.wHour);
    b.ch(':');
    two(st.wMinute);
    b.ch(':');
    two(st.wSecond);
    b.ch('.');
    b.ch(static_cast<char>('0' + st.wMilliseconds / 100));
    two(st.wMilliseconds % 100);
}

// ---- marked operations --------------------------------------------------------------

struct Slot
{
    std::atomic<int> state{0}; // 0 free, 1 being filled, 2 pending
    std::atomic<int> looks{0}; // snapshots taken of it
    DWORD tid = 0;
    LONGLONG t0 = 0;
    const char* what = nullptr;
};
constexpr int SLOTS = 64;
Slot g_slots[SLOTS];

// Per label and per priority the process had when the operation ended (launched, normal).
struct Stat
{
    std::atomic<const char*> what{nullptr};
    std::atomic<unsigned long long> n[2], sum_us[2], max_us[2], over10[2], over100[2], over400[2], over1000[2];
    std::atomic<int> snapshots{0};
};
// A label that is slow all the time must not fill the log: its later stalls are still
// counted and still get their SLOW line.
constexpr int MAX_SNAPSHOTS_PER_LABEL = 150;
constexpr int STATS = 48;
Stat g_stats[STATS];

Stat* statFor(const char* what)
{
    for (Stat& s : g_stats)
    {
        const char* have = s.what.load();
        if (have == what)
            return &s;
        if (have == nullptr)
        {
            const char* expected = nullptr;
            if (s.what.compare_exchange_strong(expected, what) || expected == what)
                return &s;
        }
    }
    return nullptr;
}

struct Name
{
    std::atomic<DWORD> tid{0};
    std::atomic<const char*> name{nullptr};
};
constexpr int NAMES = 64;
Name g_names[NAMES];

const char* nameOf(DWORD tid)
{
    for (Name& n : g_names)
        if (n.tid.load() == tid)
            return n.name.load();
    return nullptr;
}

// ---- what the kernel reports (the layouts are the documented-by-use ones of ntdll) ----

struct SystemPerformance // SystemPerformanceInformation, class 2
{
    LARGE_INTEGER IdleProcessTime, IoReadTransferCount, IoWriteTransferCount, IoOtherTransferCount;
    ULONG IoReadOperationCount, IoWriteOperationCount, IoOtherOperationCount;
    ULONG AvailablePages, CommittedPages, CommitLimit, PeakCommitment;
    ULONG PageFaultCount, CopyOnWriteCount, TransitionCount, CacheTransitionCount, DemandZeroCount;
    ULONG PageReadCount, PageReadIoCount, CacheReadCount, CacheIoCount;
    ULONG DirtyPagesWriteCount, DirtyWriteIoCount, MappedPagesWriteCount, MappedWriteIoCount;
    ULONG PagedPoolPages, NonPagedPoolPages, PagedPoolAllocs, PagedPoolFrees, NonPagedPoolAllocs, NonPagedPoolFrees;
    ULONG FreeSystemPtes, ResidentSystemCodePage, TotalSystemDriverPages, TotalSystemCodePages;
    ULONG NonPagedPoolLookasideHits, PagedPoolLookasideHits, AvailablePagedPoolPages;
    ULONG ResidentSystemCachePage, ResidentPagedPoolPage, ResidentSystemDriverPage;
    ULONG CcFastRead[4], CcFastMdlRead[4], CcMapData[4], CcPinMappedDataCount, CcPinRead[4], CcCopyRead[4], CcMdlRead[4];
    ULONG CcReadAheadIos, CcLazyWriteIos, CcLazyWritePages, CcDataFlushes, CcDataPages;
    ULONG ContextSwitches, FirstLevelTbFills, SecondLevelTbFills, SystemCalls;
};
static_assert(offsetof(SystemPerformance, AvailablePages) == 44, "SystemPerformanceInformation layout");
static_assert(offsetof(SystemPerformance, ContextSwitches) == 296, "SystemPerformanceInformation layout");

struct ProcessorPerformance // SystemProcessorPerformanceInformation, class 8, one per CPU
{
    LARGE_INTEGER IdleTime, KernelTime, UserTime, DpcTime, InterruptTime;
    ULONG InterruptCount;
};
static_assert(sizeof(ProcessorPerformance) == 48, "SystemProcessorPerformanceInformation layout");

struct NtUnicodeString
{
    USHORT Length, MaximumLength;
    PWSTR Buffer;
};
struct NtClientId
{
    HANDLE UniqueProcess, UniqueThread;
};
struct SystemThread
{
    LARGE_INTEGER KernelTime, UserTime, CreateTime;
    ULONG WaitTime;
    PVOID StartAddress;
    NtClientId ClientId;
    LONG Priority, BasePriority;
    ULONG ContextSwitches, ThreadState, WaitReason;
};
struct SystemProcess // SystemProcessInformation, class 5
{
    ULONG NextEntryOffset, NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG HardFaultCount, NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LARGE_INTEGER CreateTime, UserTime, KernelTime;
    NtUnicodeString ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId, InheritedFromUniqueProcessId;
    ULONG HandleCount, SessionId;
    ULONG_PTR UniqueProcessKey;
    SIZE_T PeakVirtualSize, VirtualSize;
    ULONG PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivatePageCount;
    LARGE_INTEGER ReadOperationCount, WriteOperationCount, OtherOperationCount;
    LARGE_INTEGER ReadTransferCount, WriteTransferCount, OtherTransferCount;
    SystemThread Threads[1];
};
#if defined(_WIN64)
static_assert(sizeof(SystemThread) == 0x50, "SYSTEM_THREAD_INFORMATION layout");
static_assert(offsetof(SystemProcess, Threads) == 0x100, "SYSTEM_PROCESS_INFORMATION layout");
#else
static_assert(sizeof(SystemThread) == 0x40, "SYSTEM_THREAD_INFORMATION layout");
static_assert(offsetof(SystemProcess, Threads) == 0xB8, "SYSTEM_PROCESS_INFORMATION layout");
#endif

struct ThreadBasic // ThreadBasicInformation, class 0
{
    LONG ExitStatus;
    PVOID TebBaseAddress;
    NtClientId ClientId;
    ULONG_PTR AffinityMask;
    LONG Priority, BasePriority;
};

using NtQuerySystemInformationFn = LONG(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtQueryTimerResolutionFn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
using NtProcessInformationFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtSetProcessInformationFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);
NtQuerySystemInformationFn g_query_system = nullptr;
NtQueryInformationThreadFn g_query_thread = nullptr;
NtProcessInformationFn g_query_process = nullptr;
NtSetProcessInformationFn g_set_process = nullptr;
constexpr ULONG PROCESS_IO_PRIORITY = 33;   // 0 very low, 1 low, 2 normal
constexpr ULONG PROCESS_PAGE_PRIORITY = 39; // 1 to 5, 5 normal
DWORD g_launched_class = 0;
ULONG g_launched_io = 0, g_launched_page = 0;
// Whether the launch values could be read: a property that couldn't is left alone by the
// experiment, and the "launched with" line shows the status the read returned.
bool g_io_known = false, g_page_known = false;

const char* stateName(ULONG s)
{
    static const char* const names[] = {"Initialized", "Ready", "Running", "Standby", "Terminated",
                                        "Waiting", "Transition", "DeferredReady", "GateWait", "WaitingForProcessInSwap"};
    return s < sizeof names / sizeof names[0] ? names[s] : "?";
}
const char* reasonName(ULONG r)
{
    static const char* const names[] = {
        "Executive", "FreePage", "PageIn", "PoolAllocation", "DelayExecution", "Suspended", "UserRequest",
        "WrExecutive", "WrFreePage", "WrPageIn", "WrPoolAllocation", "WrDelayExecution", "WrSuspended",
        "WrUserRequest", "WrEventPair", "WrQueue", "WrLpcReceive", "WrLpcReply", "WrVirtualMemory", "WrPageOut",
        "WrRendezvous", "WrKeyedEvent", "WrTerminated", "WrProcessInSwap", "WrCpuRateControl", "WrCalloutStack",
        "WrKernel", "WrResource", "WrPushLock", "WrMutex", "WrQuantumEnd", "WrDispatchInt", "WrPreempted",
        "WrYieldExecution", "WrFastMutex", "WrGuardedMutex", "WrRundown", "WrAlertByThreadId", "WrDeferredPreempt",
        "WrPhysicalFault", "WrIoRing", "WrMdlCache"};
    return r < sizeof names / sizeof names[0] ? names[r] : "?";
}

// ---- samples ------------------------------------------------------------------------

constexpr int MAX_CPU = 8;
constexpr int MAX_PROC = 384;
constexpr int MAX_THR = 160;

struct ProcRow
{
    DWORD pid, parent;
    LONG base_priority;
    ULONG threads;
    char name[24];
    ULONGLONG cpu; // kernel + user, 100 ns
    ULONG page_faults, hard_faults;
    ULONGLONG reads, writes, others;
};
struct ThreadRow
{
    DWORD tid;
    ULONGLONG kernel, user; // 100 ns
    ULONG switches, state, reason;
    LONG priority, base;
};
// A thread of any process: who has the CPU when ours don't.
struct AnyThread
{
    DWORD tid;
    int proc; // index into Sample::proc
    ULONGLONG cpu;
    LONG priority, base;
    ULONG state;
    ULONG_PTR start;
};
constexpr int MAX_ALL = 4096;
struct Sample
{
    LONGLONG t = 0;
    int nall = 0;
    AnyThread all[MAX_ALL];
    ULONGLONG idle_cpu = 0; // the Idle process's time, all CPUs together
    LONG perf_status = 0, cpu_status = 0, proc_status = 0;
    SystemPerformance perf;
    ProcessorPerformance cpu[MAX_CPU];
    int nproc = 0;
    ProcRow proc[MAX_PROC];
    int nthr = 0;
    ThreadRow thr[MAX_THR];
};

int g_ncpu = 1;
constexpr int RING = 8;
Sample g_ring[RING];
int g_ring_count = 0; // samples taken so far; the newest is g_ring[(g_ring_count - 1) % RING]
Sample g_now;
constexpr ULONG BIG = 4 * 1024 * 1024;
unsigned char* g_big = nullptr;
// One watchdog at a time uses g_big, g_now and the ring.
std::atomic<bool> g_busy{false};

void collect(Sample& s)
{
    s.t = qpcNow();
    union
    {
        SystemPerformance perf;
        unsigned char raw[1024]; // newer Windows versions append fields
    } p;
    std::memset(&p, 0, sizeof p);
    s.perf_status = g_query_system(2, &p, sizeof p, nullptr);
    s.perf = p.perf;
    std::memset(s.cpu, 0, sizeof s.cpu);
    s.cpu_status = g_query_system(8, s.cpu, static_cast<ULONG>(sizeof(ProcessorPerformance) * g_ncpu), nullptr);
    s.nproc = 0;
    s.nthr = 0;
    s.nall = 0;
    s.idle_cpu = 0;
    s.proc_status = g_query_system(5, g_big, BIG, nullptr);
    if (s.proc_status < 0)
        return;
    const DWORD own = GetCurrentProcessId();
    const unsigned char* at = g_big;
    while (true)
    {
        const SystemProcess* sp = reinterpret_cast<const SystemProcess*>(at);
        if (s.nproc < MAX_PROC)
        {
            ProcRow& r = s.proc[s.nproc++];
            r.pid = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(sp->UniqueProcessId));
            r.parent = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(sp->InheritedFromUniqueProcessId));
            r.base_priority = sp->BasePriority;
            r.threads = sp->NumberOfThreads;
            int n = 0;
            if (sp->ImageName.Buffer)
                for (; n < static_cast<int>(sp->ImageName.Length / 2) && n < 23; n++)
                {
                    const WCHAR c = sp->ImageName.Buffer[n];
                    r.name[n] = c >= 32 && c < 127 ? static_cast<char>(c) : '?';
                }
            else
                for (const char* idle = "Idle"; *idle; idle++)
                    r.name[n++] = *idle;
            r.name[n] = 0;
            r.cpu = static_cast<ULONGLONG>(sp->KernelTime.QuadPart + sp->UserTime.QuadPart);
            r.page_faults = sp->PageFaultCount;
            r.hard_faults = sp->HardFaultCount;
            r.reads = static_cast<ULONGLONG>(sp->ReadOperationCount.QuadPart);
            r.writes = static_cast<ULONGLONG>(sp->WriteOperationCount.QuadPart);
            r.others = static_cast<ULONGLONG>(sp->OtherOperationCount.QuadPart);
            if (r.pid == 0)
                s.idle_cpu = r.cpu;
            else
                for (ULONG i = 0; i < sp->NumberOfThreads && s.nall < MAX_ALL; i++)
                {
                    const SystemThread& st = sp->Threads[i];
                    AnyThread& a = s.all[s.nall++];
                    a.tid = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(st.ClientId.UniqueThread));
                    a.proc = s.nproc - 1;
                    a.cpu = static_cast<ULONGLONG>(st.KernelTime.QuadPart + st.UserTime.QuadPart);
                    a.priority = st.Priority;
                    a.base = st.BasePriority;
                    a.state = st.ThreadState;
                    a.start = reinterpret_cast<ULONG_PTR>(st.StartAddress);
                }
            if (r.pid == own)
                for (ULONG i = 0; i < sp->NumberOfThreads && s.nthr < MAX_THR; i++)
                {
                    const SystemThread& st = sp->Threads[i];
                    ThreadRow& tr = s.thr[s.nthr++];
                    tr.tid = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(st.ClientId.UniqueThread));
                    tr.kernel = static_cast<ULONGLONG>(st.KernelTime.QuadPart);
                    tr.user = static_cast<ULONGLONG>(st.UserTime.QuadPart);
                    tr.switches = st.ContextSwitches;
                    tr.state = st.ThreadState;
                    tr.reason = st.WaitReason;
                    tr.priority = st.Priority;
                    tr.base = st.BasePriority;
                }
        }
        if (sp->NextEntryOffset == 0)
            break;
        at += sp->NextEntryOffset;
    }
}

const ProcRow* findProc(const Sample& s, DWORD pid, int hint)
{
    if (hint < s.nproc && s.proc[hint].pid == pid)
        return &s.proc[hint];
    for (int i = 0; i < s.nproc; i++)
        if (s.proc[i].pid == pid)
            return &s.proc[i];
    return nullptr;
}
const ThreadRow* findThread(const Sample& s, DWORD tid)
{
    for (int i = 0; i < s.nthr; i++)
        if (s.thr[i].tid == tid)
            return &s.thr[i];
    return nullptr;
}

// Tenths of a percent of one CPU that `delta` (100 ns) is of `dt` (QPC ticks).
long long permille(ULONGLONG delta, LONGLONG dt)
{
    const long long dt_100ns = static_cast<long long>(dt * 10000000 / clock0().freq);
    return dt_100ns > 0 ? static_cast<long long>(delta) * 1000 / dt_100ns : 0;
}

// Memory, paging and per-CPU figures of `now` against `base`, on one line.
void systemLine(Buf& b, const Sample& base, const Sample& now)
{
    const LONGLONG dt = now.t - base.t;
    const SystemPerformance& a = base.perf;
    const SystemPerformance& z = now.perf;
    b.s(" over_ms=");
    b.ms(dt);
    if (now.perf_status < 0)
    {
        b.s(" perf_status=0x");
        b.x(static_cast<ULONG>(now.perf_status));
    }
    b.kv("avail_mb", static_cast<unsigned long long>(z.AvailablePages) * 4 / 1024);
    b.kv("commit_mb", static_cast<unsigned long long>(z.CommittedPages) * 4 / 1024);
    b.kv("commit_limit_mb", static_cast<unsigned long long>(z.CommitLimit) * 4 / 1024);
    b.kv("faults", z.PageFaultCount - a.PageFaultCount);
    b.kv("demand_zero", z.DemandZeroCount - a.DemandZeroCount);
    b.kv("transition", z.TransitionCount - a.TransitionCount);
    b.kv("cow", z.CopyOnWriteCount - a.CopyOnWriteCount);
    b.kv("pages_read", z.PageReadCount - a.PageReadCount);
    b.kv("page_read_ios", z.PageReadIoCount - a.PageReadIoCount);
    b.kv("pagefile_pages_written", z.DirtyPagesWriteCount - a.DirtyPagesWriteCount);
    b.kv("mapped_pages_written", z.MappedPagesWriteCount - a.MappedPagesWriteCount);
    b.kv("cache_reads", z.CacheReadCount - a.CacheReadCount);
    b.kv("io_reads", z.IoReadOperationCount - a.IoReadOperationCount);
    b.kv("io_writes", z.IoWriteOperationCount - a.IoWriteOperationCount);
    b.kv("switches", z.ContextSwitches - a.ContextSwitches);
    b.kv("syscalls", z.SystemCalls - a.SystemCalls);
    b.s(" idle_process%=");
    b.fixed(permille(now.idle_cpu - base.idle_cpu, dt), 1);
    for (int c = 0; c < g_ncpu; c++)
    {
        const ProcessorPerformance& pa = base.cpu[c];
        const ProcessorPerformance& pz = now.cpu[c];
        b.s(" | cpu");
        b.u(static_cast<unsigned>(c));
        b.s(" idle%=");
        b.fixed(permille(static_cast<ULONGLONG>(pz.IdleTime.QuadPart - pa.IdleTime.QuadPart), dt), 1);
        b.s(" user%=");
        b.fixed(permille(static_cast<ULONGLONG>(pz.UserTime.QuadPart - pa.UserTime.QuadPart), dt), 1);
        b.s(" dpc%=");
        b.fixed(permille(static_cast<ULONGLONG>(pz.DpcTime.QuadPart - pa.DpcTime.QuadPart), dt), 1);
        b.s(" irq%=");
        b.fixed(permille(static_cast<ULONGLONG>(pz.InterruptTime.QuadPart - pa.InterruptTime.QuadPart), dt), 1);
        // KernelTime holds the idle, DPC and interrupt time as well.
        b.s(" kernel%=");
        b.fixed(permille(static_cast<ULONGLONG>((pz.KernelTime.QuadPart - pa.KernelTime.QuadPart) -
                                                (pz.IdleTime.QuadPart - pa.IdleTime.QuadPart) -
                                                (pz.DpcTime.QuadPart - pa.DpcTime.QuadPart) -
                                                (pz.InterruptTime.QuadPart - pa.InterruptTime.QuadPart)),
                         dt),
                1);
        b.kv("interrupts", pz.InterruptCount - pa.InterruptCount);
    }
}

// The `count` processes that used the most CPU between the two samples.
void topProcesses(Buf& b, const Sample& base, const Sample& now, int count)
{
    const LONGLONG dt = now.t - base.t;
    bool used[MAX_PROC] = {};
    for (int k = 0; k < count; k++)
    {
        int best = -1;
        ULONGLONG best_cpu = 0;
        for (int i = 0; i < now.nproc; i++)
        {
            if (used[i] || now.proc[i].pid == 0)
                continue;
            const ProcRow* was = findProc(base, now.proc[i].pid, i);
            const ULONGLONG d = now.proc[i].cpu - (was ? was->cpu : 0);
            if (best < 0 || d > best_cpu)
            {
                best = i;
                best_cpu = d;
            }
        }
        if (best < 0 || best_cpu == 0)
            break;
        used[best] = true;
        const ProcRow& r = now.proc[best];
        const ProcRow* was = findProc(base, r.pid, best);
        b.ch(' ');
        b.s(r.name);
        b.ch('(');
        b.u(r.pid);
        b.s(") cpu%=");
        b.fixed(permille(best_cpu, dt), 1);
        b.kv("faults", r.page_faults - (was ? was->page_faults : 0));
        b.kv("hard", r.hard_faults - (was ? was->hard_faults : 0));
        b.kv("io", (r.reads + r.writes + r.others) - (was ? was->reads + was->writes + was->others : 0));
        b.ch(';');
    }
}

constexpr size_t SNAP_CAP = 256 * 1024;
char* g_snap = nullptr;

const AnyThread* findAny(const Sample& s, DWORD tid, int hint)
{
    for (int d = 0; d < 48; d++)
    {
        if (hint + d < s.nall && s.all[hint + d].tid == tid)
            return &s.all[hint + d];
        if (hint - d >= 0 && hint - d < s.nall && s.all[hint - d].tid == tid)
            return &s.all[hint - d];
    }
    for (int i = 0; i < s.nall; i++)
        if (s.all[i].tid == tid)
            return &s.all[i];
    return nullptr;
}

// The `count` threads of the whole system that used the most CPU between the two samples,
// with their priorities: a thread of ours that is Ready waits behind the ones above it.
void topThreads(Buf& b, const Sample& base, const Sample& now, int count)
{
    const LONGLONG dt = now.t - base.t;
    static ULONGLONG delta[MAX_ALL];
    for (int i = 0; i < now.nall; i++)
    {
        const AnyThread* was = findAny(base, now.all[i].tid, i);
        delta[i] = was && now.all[i].cpu >= was->cpu ? now.all[i].cpu - was->cpu : 0;
    }
    for (int k = 0; k < count; k++)
    {
        int best = -1;
        for (int i = 0; i < now.nall; i++)
            if (delta[i] && (best < 0 || delta[i] > delta[best]))
                best = i;
        if (best < 0)
            break;
        const AnyThread& a = now.all[best];
        b.ch(' ');
        b.s(now.proc[a.proc].name);
        b.ch('(');
        b.u(now.proc[a.proc].pid);
        b.s(") t");
        b.u(a.tid);
        b.s(" priority=");
        b.i(a.priority);
        b.s(" base=");
        b.i(a.base);
        b.ch(' ');
        b.s(stateName(a.state));
        b.s(" start=0x");
        b.x(a.start);
        b.s(" cpu%=");
        b.fixed(permille(delta[best], dt), 1);
        b.ch(';');
        delta[best] = 0;
    }
}

// Every process: its parent, base priority and CPU time so far. Shows what started what.
void processTable(const Sample& s)
{
    Buf b(g_snap, SNAP_CAP);
    stamp(b);
    b.s("process table (pid parent base_priority threads cpu_ms name):\n");
    for (int i = 0; i < s.nproc; i++)
    {
        const ProcRow& r = s.proc[i];
        b.s("  proc ");
        b.u(r.pid);
        b.ch(' ');
        b.u(r.parent);
        b.ch(' ');
        b.i(r.base_priority);
        b.ch(' ');
        b.u(r.threads);
        b.ch(' ');
        b.u(r.cpu / 10000);
        b.ch(' ');
        b.s(r.name);
        b.ch('\n');
    }
    out(b);
}

// ---- modules and stacks -------------------------------------------------------------

struct Module
{
    ULONG_PTR base, end, code_start, code_end;
    char name[28];
};
constexpr int MAX_MODULES = 256;
Module g_modules[2][MAX_MODULES];
int g_module_count[2] = {0, 0};
std::atomic<int> g_module_table{0};
std::atomic<ULONG_PTR> g_logged_bases[MAX_MODULES];

// Called at normal priority (it reads the loader's module list). Writes a line for each
// module not seen before: what a return address has to be matched against afterwards.
void refreshModules()
{
    const int next = 1 - g_module_table.load();
    HMODULE mods[MAX_MODULES];
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &needed))
    {
        char storage[160];
        Buf b(storage, sizeof storage);
        stamp(b);
        b.s("ERROR K32EnumProcessModules failed, error ");
        b.u(GetLastError());
        b.ch('\n');
        out(b);
        return;
    }
    const int count = static_cast<int>(std::min<size_t>(needed / sizeof(HMODULE), MAX_MODULES));
    int n = 0;
    for (int i = 0; i < count; i++)
    {
        MODULEINFO mi;
        if (!K32GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi))
            continue; // unloaded since the list was read
        Module& m = g_modules[next][n];
        m.base = reinterpret_cast<ULONG_PTR>(mi.lpBaseOfDll);
        m.end = m.base + mi.SizeOfImage;
        WCHAR wide[64];
        const DWORD len = K32GetModuleBaseNameW(GetCurrentProcess(), mods[i], wide, 64);
        int k = 0;
        for (; k < static_cast<int>(len) && k < 27; k++)
            m.name[k] = wide[k] >= 32 && wide[k] < 127 ? static_cast<char>(wide[k]) : '?';
        m.name[k] = 0;
        // Through ReadProcessMemory, which fails where a plain read of a module unloaded
        // since the list was made would fault.
        IMAGE_DOS_HEADER dos_copy;
        IMAGE_NT_HEADERS nt_copy;
        if (!ReadProcessMemory(GetCurrentProcess(), mi.lpBaseOfDll, &dos_copy, sizeof dos_copy, nullptr) ||
            !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(m.base + dos_copy.e_lfanew), &nt_copy,
                               sizeof nt_copy, nullptr))
            continue;
        const IMAGE_NT_HEADERS* nt = &nt_copy;
        m.code_start = m.base + nt->OptionalHeader.BaseOfCode;
        m.code_end = m.code_start + nt->OptionalHeader.SizeOfCode;
        n++;

        bool logged = false;
        int free_at = -1;
        for (int j = 0; j < MAX_MODULES; j++)
        {
            const ULONG_PTR have = g_logged_bases[j].load();
            if (have == m.base)
            {
                logged = true;
                break;
            }
            if (have == 0)
            {
                free_at = j;
                break;
            }
        }
        if (logged || free_at < 0)
            continue;
        g_logged_bases[free_at] = m.base;
        char storage[512];
        Buf b(storage, sizeof storage);
        stamp(b);
        b.s("module ");
        b.s(m.name);
        b.s(" base=0x");
        b.x(m.base);
        b.s(" size=0x");
        b.x(mi.SizeOfImage);
        b.s(" code=0x");
        b.x(nt->OptionalHeader.BaseOfCode);
        b.s("+0x");
        b.x(nt->OptionalHeader.SizeOfCode);
        b.s(" timestamp=0x");
        b.x(nt->FileHeader.TimeDateStamp);
        // The PDB this image was linked with, for the symbol server.
        const IMAGE_DATA_DIRECTORY& dbg = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
        if (dbg.VirtualAddress && dbg.VirtualAddress + dbg.Size <= mi.SizeOfImage)
        {
            IMAGE_DEBUG_DIRECTORY dir[8];
            const DWORD entries = std::min<DWORD>(dbg.Size / sizeof(IMAGE_DEBUG_DIRECTORY), 8);
            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(m.base + dbg.VirtualAddress), dir,
                                   entries * sizeof(IMAGE_DEBUG_DIRECTORY), nullptr))
                continue;
            for (DWORD d = 0; d < entries; d++)
            {
                if (dir[d].Type != IMAGE_DEBUG_TYPE_CODEVIEW || dir[d].AddressOfRawData == 0 ||
                    dir[d].AddressOfRawData + dir[d].SizeOfData > mi.SizeOfImage || dir[d].SizeOfData < 25)
                    continue;
                unsigned char cv[24 + 200] = {};
                const DWORD cv_size = std::min<DWORD>(dir[d].SizeOfData, sizeof cv - 1);
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(m.base + dir[d].AddressOfRawData), cv,
                                       cv_size, nullptr) ||
                    std::memcmp(cv, "RSDS", 4) != 0)
                    continue;
                // GUID as the symbol server spells it: Data1, Data2, Data3 big-endian, Data4 as is, then the age.
                b.s(" pdb_id=");
                const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
                for (int g : order)
                {
                    b.ch("0123456789ABCDEF"[cv[4 + g] >> 4]);
                    b.ch("0123456789ABCDEF"[cv[4 + g] & 15]);
                }
                DWORD age;
                std::memcpy(&age, cv + 20, 4);
                b.x(age);
                b.s(" pdb=");
                for (DWORD c = 24; c < cv_size && cv[c] && b.n < 480; c++)
                    b.ch(cv[c] >= 32 && cv[c] < 127 ? static_cast<char>(cv[c]) : '?');
                break;
            }
        }
        b.ch('\n');
        out(b);
    }
    g_module_count[next] = n;
    g_module_table = next;
}

// "name+0xoffset" when `v` lies in a module's code.
bool appendCode(Buf& b, ULONG_PTR v)
{
    const int table = g_module_table.load();
    for (int i = 0; i < g_module_count[table]; i++)
    {
        const Module& m = g_modules[table][i];
        if (v >= m.code_start && v < m.code_end)
        {
            b.s(m.name);
            b.s("+0x");
            b.x(v - m.base);
            return true;
        }
    }
    return false;
}

constexpr int STACK_WORDS = 3072;
constexpr int STACK_HITS = 40;
ULONG_PTR g_stack_copy[STACK_WORDS];
std::atomic<DWORD> g_watchdog_tids[MAX_CPU];

// The instruction pointer and the code addresses on the stack of one thread of this
// process. They come from a scan of the stack, not from an unwind, so stale return
// addresses of earlier calls can appear among the real ones: what a walk needs (the
// function tables) sits behind locks that a suspended thread may hold.
void appendStack(Buf& b, DWORD tid)
{
    b.s("  stack t");
    b.u(tid);
    const char* name = nameOf(tid);
    if (name)
    {
        b.ch(' ');
        b.s(name);
    }
    b.s(": ");
    const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h)
    {
        b.s("OpenThread failed, error ");
        b.u(GetLastError());
        b.ch('\n');
        return;
    }
    if (SuspendThread(h) == static_cast<DWORD>(-1))
    {
        b.s("SuspendThread failed, error ");
        b.u(GetLastError());
        b.ch('\n');
        CloseHandle(h);
        return;
    }
    CONTEXT ctx;
    std::memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_CONTROL;
    ULONG_PTR ip = 0, sp = 0;
    int words = 0;
    DWORD context_error = 0;
    LONG basic_status = 0;
    if (GetThreadContext(h, &ctx))
    {
#if defined(_WIN64)
        ip = ctx.Rip;
        sp = ctx.Rsp;
#else
        ip = ctx.Eip;
        sp = ctx.Esp;
#endif
        ThreadBasic basic;
        basic_status = g_query_thread(h, 0, &basic, sizeof basic, nullptr);
        if (basic_status >= 0 && basic.TebBaseAddress)
        {
            const NT_TIB* tib = static_cast<const NT_TIB*>(basic.TebBaseAddress);
            const ULONG_PTR top = reinterpret_cast<ULONG_PTR>(tib->StackBase);
            const ULONG_PTR limit = reinterpret_cast<ULONG_PTR>(tib->StackLimit);
            if (sp >= limit && sp < top)
            {
                const ULONG_PTR* from = reinterpret_cast<const ULONG_PTR*>(sp & ~(sizeof(ULONG_PTR) - 1));
                words = static_cast<int>(std::min<ULONG_PTR>((top - reinterpret_cast<ULONG_PTR>(from)) / sizeof(ULONG_PTR), STACK_WORDS));
                std::memcpy(g_stack_copy, from, static_cast<size_t>(words) * sizeof(ULONG_PTR));
            }
        }
    }
    else
        context_error = GetLastError();
    ResumeThread(h);
    CloseHandle(h);

    if (context_error)
    {
        b.s("GetThreadContext failed, error ");
        b.u(context_error);
        b.ch('\n');
        return;
    }
    b.s("ip=");
    if (!appendCode(b, ip))
    {
        b.s("0x");
        b.x(ip);
    }
    if (basic_status < 0)
    {
        b.s(" (thread information status 0x");
        b.x(static_cast<ULONG>(basic_status));
        b.ch(')');
    }
    b.s(" |");
    int hits = 0;
    for (int i = 0; i < words && hits < STACK_HITS; i++)
    {
        const size_t mark = b.n;
        b.ch(' ');
        if (appendCode(b, g_stack_copy[i]))
            hits++;
        else
            b.n = mark;
    }
    b.ch('\n');
}

// PEB->LoaderLock: the critical section every DLL_THREAD_ATTACH and DLL_THREAD_DETACH
// notification, and every DLL load, runs under.
void appendLoaderLock(Buf& b)
{
    const unsigned char* teb = reinterpret_cast<const unsigned char*>(NtCurrentTeb());
    const unsigned char* peb = *reinterpret_cast<unsigned char* const*>(teb + (sizeof(void*) == 8 ? 0x60 : 0x30));
    const RTL_CRITICAL_SECTION* lock =
        *reinterpret_cast<RTL_CRITICAL_SECTION* const*>(peb + (sizeof(void*) == 8 ? 0x110 : 0xA0));
    const DWORD owner = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(lock->OwningThread));
    b.s("  loader lock: owner=");
    if (owner)
    {
        b.ch('t');
        b.u(owner);
        const char* name = nameOf(owner);
        if (name)
        {
            b.ch(' ');
            b.s(name);
        }
    }
    else
        b.s("nobody");
    b.s(" lock_count=");
    b.i(lock->LockCount);
    b.s(" recursion=");
    b.i(lock->RecursionCount);
    b.ch('\n');
}

// The newest ring sample taken at or before `t` (the oldest when all are newer).
const Sample* baseFor(LONGLONG t)
{
    const int have = std::min(g_ring_count, RING);
    const Sample* best = nullptr;
    for (int k = 0; k < have; k++)
    {
        const Sample* s = &g_ring[(g_ring_count - 1 - k) % RING];
        best = s;
        if (s->t <= t)
            break;
    }
    return best;
}

void snapshot(const char* what, DWORD tid, LONGLONG t0, int look)
{
    const LONGLONG begun = qpcNow();
    collect(g_now);
    const LONGLONG collected = qpcNow();
    const Sample* base = baseFor(t0);
    Buf b(g_snap, SNAP_CAP);
    stamp(b);
    b.s("STALL look=");
    b.i(look);
    b.s(" what=\"");
    b.s(what);
    b.s("\" thread=t");
    b.u(tid);
    b.s(" pending_ms=");
    b.ms(begun - t0);
    b.s(" process_priority=");
    b.s(modeName(g_mode.load()));
    utc(b);
    b.ch('\n');
    if (g_now.proc_status < 0)
    {
        b.s("  process list status 0x");
        b.x(static_cast<ULONG>(g_now.proc_status));
        b.ch('\n');
    }
    if (base)
    {
        b.s("  system:");
        systemLine(b, *base, g_now);
        b.s("\n  processes:");
        topProcesses(b, *base, g_now, 8);
        b.s("\n  busiest threads:");
        topThreads(b, *base, g_now, 10);
        b.ch('\n');
    }
    appendLoaderLock(b);
    const LONGLONG dt = base ? g_now.t - base->t : 0;
    for (int i = 0; i < g_now.nthr; i++)
    {
        const ThreadRow& r = g_now.thr[i];
        const ThreadRow* was = base ? findThread(*base, r.tid) : nullptr;
        b.s("  thread t");
        b.u(r.tid);
        const char* name = nameOf(r.tid);
        if (name)
        {
            b.ch(' ');
            b.s(name);
        }
        if (r.tid == tid)
            b.s(" <<< the pending one");
        b.s(" priority=");
        b.i(r.priority);
        b.s(" base=");
        b.i(r.base);
        b.s(" state=");
        b.s(stateName(r.state));
        if (r.state == 5 || r.state == 1)
        {
            b.s(" reason=");
            b.s(reasonName(r.reason));
        }
        if (was)
        {
            b.s(" kernel%=");
            b.fixed(permille(r.kernel - was->kernel, dt), 1);
            b.s(" user%=");
            b.fixed(permille(r.user - was->user, dt), 1);
            b.kv("switches", r.switches - was->switches);
        }
        else
            b.s(" (new since the base sample)");
        b.ch('\n');
    }
    const LONGLONG stacks_begun = qpcNow();
    const DWORD self = GetCurrentThreadId();
    // The pending thread first, then the others.
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < g_now.nthr; i++)
        {
            const DWORD t = g_now.thr[i].tid;
            if ((t == tid) != (pass == 0) || t == self)
                continue;
            bool watchdog = false;
            for (int c = 0; c < g_ncpu; c++)
                watchdog = watchdog || g_watchdog_tids[c].load() == t;
            if (watchdog)
                continue;
            // A thread that is Ready has to be given a CPU before it can be suspended, and
            // when ours are starved that takes seconds each (19 s for one snapshot of the
            // first build). What it waits for is the CPU, so its stack says nothing more.
            if (g_now.thr[i].state == 1 || g_now.thr[i].state == 7)
            {
                b.s("  stack t");
                b.u(t);
                b.s(": not captured, the thread is waiting for a CPU\n");
                continue;
            }
            appendStack(b, t);
        }
    const LONGLONG done = qpcNow();
    b.s("  snapshot took ms: counters ");
    b.ms(collected - begun);
    b.s(", stacks ");
    b.ms(done - stacks_begun);
    b.s("\n");
    out(b);
}

void tick()
{
    Sample& s = g_ring[g_ring_count % RING];
    const Sample* prev = g_ring_count > 0 ? &g_ring[(g_ring_count - 1) % RING] : nullptr;
    collect(s);
    g_ring_count++;
    if (!prev)
        return;
    char storage[3072];
    Buf b(storage, sizeof storage);
    stamp(b);
    b.s("tick process_priority=");
    b.s(modeName(g_mode.load()));
    utc(b);
    systemLine(b, *prev, s);
    b.s(" | top:");
    topProcesses(b, *prev, s, 4);
    b.s(" | threads:");
    topThreads(b, *prev, s, 3);
    b.ch('\n');
    out(b);
    if (g_ring_count % 120 == 2)
        processTable(s);
}

std::atomic<LONGLONG> g_next_tick{0};

// What the process's priorities are now, read back from the system.
void priorityLine(const char* lead)
{
    ULONG io = 0, page = 0;
    const LONG io_status = g_query_process(GetCurrentProcess(), PROCESS_IO_PRIORITY, &io, sizeof io, nullptr);
    const LONG page_status = g_query_process(GetCurrentProcess(), PROCESS_PAGE_PRIORITY, &page, sizeof page, nullptr);
    char storage[400];
    Buf b(storage, sizeof storage);
    stamp(b);
    b.s(lead);
    b.s(" priority_class=0x");
    b.x(GetPriorityClass(GetCurrentProcess()));
    b.s(" io_priority=");
    b.u(io);
    b.s(" (status 0x");
    b.x(static_cast<ULONG>(io_status));
    b.s(") memory_priority=");
    b.u(page);
    b.s(" (status 0x");
    b.x(static_cast<ULONG>(page_status));
    b.s(")");
    utc(b);
    b.ch('\n');
    out(b);
}

// The experiment: in the odd two-minute periods of the run the process has Normal
// priority (class, I/O and memory), which is what a user who starts the app gets; in the
// even ones it has what it was launched with.
void applyMode(int mode)
{
    const DWORD cls = mode ? NORMAL_PRIORITY_CLASS : g_launched_class;
    ULONG io = mode ? 2 : g_launched_io;
    ULONG page = mode ? 5 : g_launched_page;
    const BOOL class_ok = SetPriorityClass(GetCurrentProcess(), cls);
    const DWORD class_error = class_ok ? 0 : GetLastError();
    const LONG io_status = g_io_known ? g_set_process(GetCurrentProcess(), PROCESS_IO_PRIORITY, &io, sizeof io) : 1;
    const LONG page_status = g_page_known ? g_set_process(GetCurrentProcess(), PROCESS_PAGE_PRIORITY, &page, sizeof page) : 1;
    g_mode = mode;
    char storage[300];
    Buf b(storage, sizeof storage);
    stamp(b);
    b.s("priority set for the period that starts now: ");
    b.s(modeName(mode));
    b.s(" (SetPriorityClass error ");
    b.u(class_error);
    b.s(", I/O status 0x");
    b.x(static_cast<ULONG>(io_status));
    b.s(", memory status 0x");
    b.x(static_cast<ULONG>(page_status));
    b.s("; status 1 means not set because the launch value could not be read)\n");
    out(b);
    priorityLine("priority now:");
}

DWORD WINAPI watchdogMain(LPVOID arg)
{
    const int cpu = static_cast<int>(reinterpret_cast<ULONG_PTR>(arg));
    g_watchdog_tids[cpu] = GetCurrentThreadId();
    SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << cpu);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const LONGLONG freq = clock0().freq;
    while (g_running.load())
    {
        const LONGLONG before = qpcNow();
        Sleep(20);
        const LONGLONG now = qpcNow();
        if (now - before > freq * 120 / 1000)
        {
            char storage[200];
            Buf b(storage, sizeof storage);
            stamp(b);
            b.s("LATE cpu");
            b.u(static_cast<unsigned>(cpu));
            b.s(" watchdog: a 20 ms sleep took ms=");
            b.ms(now - before);
            b.s(" process_priority=");
            b.s(modeName(g_mode.load()));
            utc(b);
            b.ch('\n');
            out(b);
        }
        bool expected = false;
        if (!g_busy.compare_exchange_strong(expected, true))
            continue;
        const int want_mode = static_cast<int>((now - clock0().t0) / (freq * 120) % 2);
        if (want_mode != g_mode.load())
            applyMode(want_mode);
        if (now >= g_next_tick.load())
        {
            g_next_tick = now + freq;
            tick();
        }
        for (Slot& slot : g_slots)
        {
            if (slot.state.load() != 2)
                continue;
            const DWORD tid = slot.tid;
            const LONGLONG t0 = slot.t0;
            const char* what = slot.what;
            const int looks = slot.looks.load();
            if (slot.state.load() != 2 || slot.t0 != t0)
                continue;
            const LONGLONG age = qpcNow() - t0;
            if ((looks == 0 && age >= freq * 400 / 1000) || (looks == 1 && age >= freq * 2))
            {
                slot.looks = looks + 1;
                Stat* st = statFor(what);
                if (st && st->snapshots.fetch_add(1) < MAX_SNAPSHOTS_PER_LABEL)
                    snapshot(what, tid, t0, looks + 1);
            }
        }
        g_busy = false;
    }
    return 0;
}

// ---- canaries -----------------------------------------------------------------------

std::atomic<unsigned long long> g_sink{0};

void errorLine(const char* text, DWORD code)
{
    char storage[240];
    Buf b(storage, sizeof storage);
    stamp(b);
    b.s("ERROR ");
    b.s(text);
    b.s(", error ");
    b.u(code);
    b.ch('\n');
    out(b);
}

DWORD WINAPI sleepCanary(LPVOID)
{
    nameThread("canary-sleep");
    while (g_running.load())
    {
        const Op op("canary sleep 10 ms");
        Sleep(10);
    }
    return 0;
}

DWORD WINAPI heapCanary(LPVOID)
{
    nameThread("canary-heap");
    while (g_running.load())
    {
        {
            // What librador's get_analog_window does for a 0.13 s window.
            const Op op("canary heap vector of 49500 ints");
            std::vector<int> v(49500);
            g_sink += static_cast<unsigned long long>(v[49499]);
        }
        unsigned char* p;
        {
            const Op op("canary VirtualAlloc 1 MB");
            p = static_cast<unsigned char*>(VirtualAlloc(nullptr, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        }
        if (!p)
        {
            errorLine("canary VirtualAlloc failed; the heap canary stops", GetLastError());
            return 1;
        }
        {
            const Op op("canary first touch of 256 new pages");
            for (size_t i = 0; i < (1 << 20); i += 4096)
                p[i] = 1;
        }
        {
            const Op op("canary VirtualFree 1 MB");
            VirtualFree(p, 0, MEM_RELEASE);
        }
        Sleep(40);
    }
    return 0;
}

struct ThreadCanaryCtx
{
    int start_slot;
    HANDLE returned;
};
DWORD WINAPI win32CanaryThread(LPVOID arg)
{
    ThreadCanaryCtx* c = static_cast<ThreadCanaryCtx*>(arg);
    end(c->start_slot);
    SetEvent(c->returned);
    return 0;
}

DWORD WINAPI threadCanary(LPVOID)
{
    nameThread("canary-threads");
    ThreadCanaryCtx c;
    c.returned = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!c.returned)
    {
        errorLine("canary CreateEvent failed; the thread canary stops", GetLastError());
        return 1;
    }
    while (g_running.load())
    {
        {
            c.start_slot = begin("canary Win32 thread: created to first statement");
            HANDLE h;
            {
                const Op op("canary Win32 thread: the CreateThread call");
                h = CreateThread(nullptr, 0, win32CanaryThread, &c, 0, nullptr);
            }
            if (!h)
            {
                end(c.start_slot);
                errorLine("canary CreateThread failed; the thread canary stops", GetLastError());
                return 1;
            }
            WaitForSingleObject(c.returned, INFINITE);
            {
                const Op op("canary Win32 thread: function returned to thread ended");
                WaitForSingleObject(h, INFINITE);
            }
            CloseHandle(h);
        }
        Sleep(150);
        {
            // The same through std::thread, which this build's runtime (winpthreads) implements.
            c.start_slot = begin("canary std::thread: created to first statement");
            const int ctor = begin("canary std::thread: the constructor");
            std::thread t([&c]() {
                end(c.start_slot);
                SetEvent(c.returned);
            });
            end(ctor);
            WaitForSingleObject(c.returned, INFINITE);
            {
                const Op op("canary std::thread: function returned to join returned");
                t.join();
            }
        }
        Sleep(150);
    }
    return 0;
}

void statsLines()
{
    for (Stat& s : g_stats)
    {
        const char* what = s.what.load();
        if (!what)
            continue;
        for (int k = 0; k < 2; k++)
        {
            const unsigned long long n = s.n[k].load();
            if (!n)
                continue;
            char storage[400];
            Buf b(storage, sizeof storage);
            stamp(b);
            b.s("stats what=\"");
            b.s(what);
            b.s("\" process_priority=");
            b.s(modeName(k));
            b.kv("n", n);
            b.kv("mean_us", s.sum_us[k].load() / n);
            b.kv("max_us", s.max_us[k].load());
            b.kv("over_10ms", s.over10[k].load());
            b.kv("over_100ms", s.over100[k].load());
            b.kv("over_400ms", s.over400[k].load());
            b.kv("over_1s", s.over1000[k].load());
            b.ch('\n');
            out(b);
        }
    }
}

// Normal priority: keeps the module table current and writes the statistics once a minute.
DWORD WINAPI housekeeping(LPVOID)
{
    nameThread("stallwatch-housekeeping");
    int rounds = 0;
    while (g_running.load())
    {
        Sleep(5000);
        refreshModules();
        if (++rounds % 12 == 0)
            statsLines();
    }
    return 0;
}

std::vector<HANDLE> g_threads;
} // namespace

double seconds() { return static_cast<double>(qpcNow() - clock0().t0) / static_cast<double>(clock0().freq); }
unsigned long threadId() { return GetCurrentThreadId(); }

void note(const char* text)
{
    if (!g_running.load())
        return;
    char storage[900];
    Buf b(storage, sizeof storage - 1);
    stamp(b);
    b.s(text);
    b.ch('\n');
    out(b);
}

void nameThread(const char* name)
{
    const DWORD tid = GetCurrentThreadId();
    for (Name& n : g_names)
        if (n.tid.load() == tid)
        {
            n.name = name;
            if (!name)
                n.tid = 0;
            return;
        }
    if (!name)
        return;
    for (Name& n : g_names)
    {
        DWORD expected = 0;
        if (n.tid.compare_exchange_strong(expected, tid))
        {
            n.name = name;
            return;
        }
    }
}

// The first build's experiment (USB thread priorities on and off) is over: the product's
// priorities are always on.
bool raisePrioritiesNow() { return true; }
void setConnectionPriorities(int) {}

int begin(const char* what)
{
    if (!g_running.load())
        return -1;
    for (int i = 0; i < SLOTS; i++)
    {
        int expected = 0;
        if (g_slots[i].state.compare_exchange_strong(expected, 1))
        {
            Slot& s = g_slots[i];
            s.tid = GetCurrentThreadId();
            s.what = what;
            s.looks = 0;
            s.t0 = qpcNow();
            s.state = 2;
            return i;
        }
    }
    return -1;
}

void end(int slot)
{
    if (slot < 0)
        return;
    Slot& s = g_slots[slot];
    const LONGLONG now = qpcNow();
    const LONGLONG t0 = s.t0;
    const char* what = s.what;
    const DWORD tid = s.tid;
    const int looks = s.looks.load();
    s.state = 0;
    const unsigned long long took_us = static_cast<unsigned long long>(us(now - t0));
    const int k = g_mode.load();
    Stat* st = statFor(what);
    if (st)
    {
        st->n[k]++;
        st->sum_us[k] += took_us;
        unsigned long long seen = st->max_us[k].load();
        while (took_us > seen && !st->max_us[k].compare_exchange_weak(seen, took_us))
        {
        }
        if (took_us >= 10000)
            st->over10[k]++;
        if (took_us >= 100000)
            st->over100[k]++;
        if (took_us >= 400000)
            st->over400[k]++;
        if (took_us >= 1000000)
            st->over1000[k]++;
    }
    if (took_us < 100000)
        return;
    char storage[400];
    Buf b(storage, sizeof storage);
    stamp(b);
    b.s("SLOW what=\"");
    b.s(what);
    b.s("\" thread=t");
    b.u(tid);
    b.s(" took_ms=");
    b.ms(now - t0);
    b.s(" snapshots=");
    b.i(looks);
    b.s(" process_priority=");
    b.s(modeName(k));
    utc(b);
    b.ch('\n');
    out(b);
}

void start(const char* out_dir)
{
    if (g_running.load())
        return;
    clock0();
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    g_query_system = reinterpret_cast<NtQuerySystemInformationFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQuerySystemInformation")));
    g_query_thread = reinterpret_cast<NtQueryInformationThreadFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationThread")));
    const NtQueryTimerResolutionFn timer_resolution =
        reinterpret_cast<NtQueryTimerResolutionFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryTimerResolution")));
    g_query_process = reinterpret_cast<NtProcessInformationFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationProcess")));
    g_set_process = reinterpret_cast<NtSetProcessInformationFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "NtSetInformationProcess")));
    if (!g_query_system || !g_query_thread || !timer_resolution || !g_query_process || !g_set_process)
        throw std::runtime_error("the stall watch cannot find ntdll's query functions");

    const std::string path = std::string(out_dir) + "/stallwatch.log";
    WCHAR wide[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide, 1024))
        throw std::runtime_error("the stall watch cannot convert its log's path: " + path);
    const HANDLE f = CreateFileW(wide, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        throw std::runtime_error("the stall watch cannot create " + path + " (error " + std::to_string(GetLastError()) + ")");
    g_file = f;

    // Everything the watchdogs touch is committed and touched now, so a snapshot never
    // waits for memory of its own.
    g_big = static_cast<unsigned char*>(VirtualAlloc(nullptr, BIG, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_snap = static_cast<char*>(VirtualAlloc(nullptr, SNAP_CAP, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_big || !g_snap)
        throw std::runtime_error("the stall watch cannot allocate its buffers");
    std::memset(g_big, 1, BIG);
    std::memset(g_snap, 1, SNAP_CAP);
    std::memset(static_cast<void*>(g_ring), 0, sizeof g_ring);
    std::memset(static_cast<void*>(&g_now), 0, sizeof g_now);

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_ncpu = static_cast<int>(std::min<DWORD>(si.dwNumberOfProcessors, MAX_CPU));
    MEMORYSTATUSEX mem;
    mem.dwLength = sizeof mem;
    GlobalMemoryStatusEx(&mem);
    ULONG timer_max = 0, timer_min = 0, timer_now = 0;
    timer_resolution(&timer_max, &timer_min, &timer_now);

    g_launched_class = GetPriorityClass(GetCurrentProcess());
    g_io_known = g_query_process(GetCurrentProcess(), PROCESS_IO_PRIORITY, &g_launched_io, sizeof g_launched_io, nullptr) >= 0;
    g_page_known = g_query_process(GetCurrentProcess(), PROCESS_PAGE_PRIORITY, &g_launched_page, sizeof g_launched_page, nullptr) >= 0;
    g_running = true;
    nameThread("main");
    {
        char storage[600];
        Buf b(storage, sizeof storage);
        stamp(b);
        b.s("stall watch started: pid=");
        b.u(GetCurrentProcessId());
        b.kv("cpus", si.dwNumberOfProcessors);
        b.kv("pointer_bits", sizeof(void*) * 8);
        b.kv("physical_mb", mem.ullTotalPhys >> 20);
        b.kv("available_mb", mem.ullAvailPhys >> 20);
        b.kv("commit_limit_mb", mem.ullTotalPageFile >> 20);
        b.kv("commit_available_mb", mem.ullAvailPageFile >> 20);
        b.s(" priority_class=0x");
        b.x(GetPriorityClass(GetCurrentProcess()));
        b.kv("timer_resolution_100ns", timer_now);
        utc(b);
        b.ch('\n');
        out(b);
    }
    priorityLine("launched with:");
    refreshModules();
    for (int c = 0; c < g_ncpu; c++)
        g_threads.push_back(CreateThread(nullptr, 0, watchdogMain, reinterpret_cast<LPVOID>(static_cast<ULONG_PTR>(c)), 0, nullptr));
    for (LPTHREAD_START_ROUTINE fn : {sleepCanary, heapCanary, threadCanary, housekeeping})
        g_threads.push_back(CreateThread(nullptr, 0, fn, nullptr, 0, nullptr));
    for (HANDLE h : g_threads)
        if (!h)
            throw std::runtime_error("the stall watch cannot create its threads");
}

void stop()
{
    if (!g_running.load())
        return;
    statsLines();
    note("stall watch stopping");
    g_running = false;
    WaitForMultipleObjects(static_cast<DWORD>(g_threads.size()), g_threads.data(), TRUE, 15000);
    for (HANDLE h : g_threads)
        CloseHandle(h);
    g_threads.clear();
    CloseHandle(g_file.exchange(INVALID_HANDLE_VALUE));
}
} // namespace qa_stall

#endif
