#include "update/Policy.h"

#include <algorithm>
#include <utility>

namespace update
{

void Schedule::look(Clocks now)
{
    if (std::max(now.mono - m_last_look.mono, now.wall - m_last_look.wall) > kTick + kSleepGap)
        m_woke_at = now.mono;
    m_last_look = now;
}

void Schedule::checked(Clocks now)
{
    m_last_check = now;
    m_last_look = now;
    m_woke_at.reset();
}

double Schedule::sinceCheck(Clocks now) const
{
    return std::max(now.mono - m_last_check.mono, now.wall - m_last_check.wall);
}

bool Schedule::due(Clocks now) const
{
    if (m_woke_at)
        return now.mono - *m_woke_at >= kWakeSettle && sinceCheck(now) >= kMinSpacing;
    return sinceCheck(now) >= kInterval;
}

double Schedule::wait(Clocks now) const
{
    double left = kInterval - sinceCheck(now);
    if (m_woke_at)
    {
        const double settle = kWakeSettle - (now.mono - *m_woke_at);
        left = settle > 0 ? settle : kMinSpacing - sinceCheck(now);
    }
    // The floor matters a hair before a deadline, as a wait can end early.
    return std::min(std::max(left, 0.05), kTick);
}

bool mayCheck(Phase phase)
{
    return phase == Phase::UpToDate || phase == Phase::Available || phase == Phase::Failed;
}

bool mayAsk(Phase phase)
{
    return phase == Phase::UpToDate || phase == Phase::Failed;
}

State afterCheck(State s, Trigger trigger, Manifest found, const Build& self)
{
    // While a scheduled check ran, somebody pressed Update or asked for a check
    // of their own: that request is next in the queue and fetches the manifest
    // again, so this answer changes nothing.
    if (trigger == Trigger::Scheduled && !mayCheck(s.st.phase))
        return s;
    // A failed install of this same build stays on show; a newer build, or
    // somebody asking again, replaces it.
    if (trigger == Trigger::Scheduled && s.st.phase == Phase::Failed && s.st.install_failed
        && s.st.commit == found.commit)
        return s;
    s.st = Status{};
    if (found.commit == self.commit || found.time <= self.time)
    {
        s.st.phase = Phase::UpToDate;
        return s;
    }
    s.st.phase = Phase::Available;
    s.st.commit = found.commit;
    s.st.version = found.version;
    s.manifest = std::move(found);
    return s;
}

State afterFailedCheck(State s, Trigger trigger, const std::string& error)
{
    if (trigger == Trigger::Scheduled)
        return s; // offline, say: the next check tries again
    s.st = Status{};
    s.st.phase = Phase::Failed;
    s.st.error = error;
    return s;
}

} // namespace update
