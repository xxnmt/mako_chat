#pragma once
#include <QtGlobal>
#include <atomic>

namespace WakeObservation {
inline std::atomic_bool configured{false};

inline int environmentOverride()
{
    const auto flag = qgetenv("MAKO_WAKE_OBSERVE");
    return flag == "1" ? 1 : flag == "0" ? 0 : -1;
}

inline bool enabled()
{
#ifdef MAKO_WAKE_TEST_SWITCH
    const int forced = environmentOverride();
#else
    static const int forced = environmentOverride();
#endif
    return forced >= 0 ? forced == 1 : configured.load(std::memory_order_relaxed);
}
}
