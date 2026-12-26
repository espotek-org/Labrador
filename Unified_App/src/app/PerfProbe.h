#pragma once
// Measurement only (performance investigation, 2026-12): with
// LABRADOR_PERF_LOG=<file> the main loop times each frame's phases, stops
// after LABRADOR_PERF_SECONDS and writes one line a frame.
#include <SDL3/SDL.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

struct PerfProbe
{
    using Clock = std::chrono::steady_clock;
    struct Frame { double start, events, update, draw, swap; int vtx, idx; };
    std::string auto_qa_path; // --auto-qa: beside its report, for the whole run
    const char* path = SDL_getenv("LABRADOR_PERF_LOG");
    void logTo(const std::string& file) { auto_qa_path = file; path = auto_qa_path.c_str(); seconds = 1e9; }
    double seconds = SDL_getenv("LABRADOR_PERF_SECONDS") ? atof(SDL_getenv("LABRADOR_PERF_SECONDS")) : 10;
    int max_frames = SDL_getenv("LABRADOR_PERF_FRAMES") ? atoi(SDL_getenv("LABRADOR_PERF_FRAMES")) : 0;
    Clock::time_point t0 = Clock::now(), last = t0;
    std::vector<Frame> frames;
    Frame f {};
    void begin() { if (path) { last = Clock::now(); f = {}; f.start = ms(t0, last); } }
    void lap(double& slot) { if (path) { const auto n = Clock::now(); slot = ms(last, n); last = n; } }
    bool end(int vtx, int idx)
    {
        if (!path) return false;
        f.vtx = vtx; f.idx = idx; frames.push_back(f);
        return max_frames > 0 ? (int)frames.size() >= max_frames : f.start > seconds * 1000;
    }
    void write()
    {
        if (!path) return;
        FILE* o = fopen(path, "w");
        // when Run() began, on the system's monotonic clock
        fprintf(o, "%.3f 0 0 0 0 0 0\n", std::chrono::duration<double, std::milli>(t0.time_since_epoch()).count());
        for (const Frame& x : frames)
            fprintf(o, "%.3f %.3f %.3f %.3f %.3f %d %d\n", x.start, x.events, x.update, x.draw, x.swap, x.vtx, x.idx);
        fclose(o);
    }
    static double ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }
};
