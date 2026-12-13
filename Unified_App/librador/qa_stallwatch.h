#pragma once

// QA only (finding F9): what the process and the guest are doing when an ordinary operation
// (a thread start, a thread exit, a heap allocation, a 10 ms sleep) takes seconds on Windows.
//
// start() opens <out_dir>/stallwatch.log and starts
//   - one watchdog thread per logical CPU, pinned to it at time-critical priority. Each
//     reports when its own wake-up comes late (that CPU did not run it), writes a one-line
//     sample of the guest every second, and, when a marked operation has been pending for
//     400 ms and again at 2 s, writes a snapshot: memory and paging counters, CPU time per
//     processor and per process over the stall, every thread of this process with its
//     state, wait reason, priority and CPU time, the loader lock's owner, and the return
//     addresses found on each thread's stack;
//   - canary threads at normal priority that repeat the operations seen to stall (sleep,
//     heap allocation, VirtualAlloc, a Win32 thread start and exit, a std::thread start and
//     join), so that one run holds hundreds of thousands of samples of each.
// Everywhere but Windows, and before start(), every call here does nothing.

namespace qa_stall
{
void start(const char* out_dir);
void stop();

// Marks an operation of the calling thread as pending until end(). Returns the slot (-1
// when the watch isn't running). An operation that took 100 ms or more gets a line of its
// own when it ends; every one is counted in the statistics for its label. `what` must be a
// string literal: it is kept by pointer.
int begin(const char* what);
void end(int slot);
struct Op
{
    int slot;
    explicit Op(const char* what) : slot(begin(what)) {}
    ~Op() { end(slot); }
    Op(const Op&) = delete;
    Op& operator=(const Op&) = delete;
};

// A line in the watch log, stamped like every other.
void note(const char* text);
// Names the calling thread in snapshots. `name` must be a string literal.
void nameThread(const char* name);

// Seconds on the clock every line of the watch log and of librador's log uses.
double seconds();
// The calling thread's Windows thread id (0 elsewhere).
unsigned long threadId();

// The first build's experiment switched the USB threads' raised priorities off for the
// connections opened in odd two-minute periods; it showed no difference in the stalls and
// is over, so this is always true. The experiment now is the process's own priority: in
// the odd two-minute periods the watch gives the process Normal priority (class, I/O and
// memory), and in the even ones what it was launched with.
bool raisePrioritiesNow();
void setConnectionPriorities(int raised);
} // namespace qa_stall
