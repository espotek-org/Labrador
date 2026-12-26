#pragma once
#include "implot.h"
#include "implot_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

// The scope's divisions: gridlines 1, 2 or 5 times a power of ten apart, as on a bench
// scope's screen. A division's size is held as its place on that ladder (0 is 1, 1 is 2,
// 2 is 5, 3 is 10, -1 is 0.5, ...).
namespace divisions
{
constexpr int kAcross = 10; // time divisions in the view after picking a time/div
constexpr int kUp = 8;      // voltage divisions after picking a V/div

// n divisions of the given step. Divides by a whole power of ten below 1, so the result is
// the double nearest the decimal (3 x 0.1 is 0.3) and its label is exact.
inline double size(int step, long long n = 1)
{
    static constexpr int mantissas[3] = { 1, 2, 5 };
    const int decade = (step >= 0 ? step : step - 2) / 3;
    const double units = static_cast<double>(n * mantissas[step - 3 * decade]);
    return decade >= 0 ? units * std::pow(10.0, decade) : units / std::pow(10.0, -decade);
}

// The step the grid uses for a view this long: the finest that fits it in max_count divisions.
inline int stepFor(double span, int max_count)
{
    int step = 3 * static_cast<int>(std::floor(std::log10(span / max_count)));
    while (size(step) * max_count < span * (1.0 - 1e-6))
        step++;
    return step;
}

// ImPlot locator: a labelled gridline at every division, zero and every tenth from it drawn
// as major. Labels that would run into each other are thinned to every 2nd, 5th, 10th...
// line, counted from zero, and one at the right edge is left out if it would be cut off.
inline void locate(ImPlotTicker& ticker, const ImPlotRange& range, float pixels, bool vertical,
    ImPlotFormatter formatter, void* formatter_data)
{
    if (!(range.Size() > 0.0))
        return;
    const int step = stepFor(range.Size(), vertical ? kUp : kAcross);
    const long long first = static_cast<long long>(std::ceil(range.Min / size(step)));
    const int idx0 = ticker.TickCount();
    float largest = 0.0f;
    for (long long n = first; size(step, n) <= range.Max; n++)
    {
        const ImVec2 label = ticker.AddTick(size(step, n), n % 10 == 0, 0, true, formatter, formatter_data).LabelSize;
        largest = std::max(largest, vertical ? label.y : label.x * 1.25f);
    }
    const double pixels_per_division = pixels * size(step) / range.Size();
    int thin = 0;
    while (size(thin) * pixels_per_division < largest)
        thin++;
    const long long every = std::llround(size(thin));
    // How far past the plot's right edge the window lets a label be drawn
    const double room = ImGui::GetWindowDrawList()->GetClipRectMax().x - ImPlot::GetCurrentPlot()->CanvasRect.Max.x;
    for (int i = idx0; i < ticker.TickCount(); i++)
    {
        ImPlotTick& tick = ticker.Ticks[i];
        const double x = (tick.PlotPos - range.Min) / range.Size() * pixels;
        tick.ShowLabel = (first + i - idx0) % every == 0 &&
            (vertical || x + tick.LabelSize.x * 0.5 <= pixels + room);
    }
}
} // namespace divisions
