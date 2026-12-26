#pragma once
#include "../core/target.hpp"
// mayag::platform::raise_ui_thread — the thread that turns input into frames
// runs ahead of background work.
//
// Measured: hand started from a terminal (no Dock launch, so no interactive
// QoS from the system) sharing the machine with a -j12 build: the 1 Hz clock
// message -- an update that bumps a counter -- "took" 2.5 s, pane messages up
// to 2 s, scrolling stalled. The work was microseconds; the thread was simply
// not scheduled. A UI must win that contest by construction, so a window app
// asks the OS for it, once, before it starts any thread (on macOS a thread's
// QoS is inherited by the threads it creates: jaal's workers, the raster
// pool, the pty readers all follow).
//
//   macOS     QOS_CLASS_USER_INTERACTIVE (what AppKit gives the main thread
//             of an app launched from the Dock)
//   Windows   THREAD_PRIORITY_ABOVE_NORMAL (the foreground boost does the rest)
//   Linux     a lower nice value for this thread, as far as RLIMIT_NICE lets
//             an unprivileged process go (many desktop distributions grant
//             it; where it's 0 nothing changes). Measured with a -j build on
//             every core: 4 ms of work took 5.2 ms instead of 10, a wake-up
//             0.07 ms instead of 1. Reset on fork, so neither the threads nor
//             the programs this one starts inherit it.
//   others    nothing

#if MAYAG_OS_APPLE
#  include <pthread/qos.h>
#elif MAYAG_OS_WINDOWS
#  include "../core/win32.hpp"
#elif MAYAG_OS_LINUX
#  include <algorithm>
#  include <cstdint>
#  include <sys/resource.h>
#  include <sys/syscall.h>
#  include <unistd.h>
#endif

#include <cstdlib>

namespace mayag::platform {

/// Raise the calling thread to the OS's interactive class. True when the OS
/// granted it; false where there is no such knob. Idempotent.
inline bool raise_ui_thread() noexcept {
    if (const char* e = std::getenv("MAYAG_UI_PRIORITY"); e != nullptr && e[0] == '0') return false;   // A/B: leave it as launched
#if MAYAG_OS_APPLE
    return pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0;
#elif MAYAG_OS_WINDOWS
    return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) != 0;
#elif MAYAG_OS_LINUX
    rlimit lim{};
    if (::getrlimit(RLIMIT_NICE, &lim) != 0) return false;
    const int lowest = 20 - static_cast<int>(std::min<rlim_t>(lim.rlim_cur, 40));   // getrlimit(2)'s encoding
    const int want = std::max(-10, lowest);
    if (want >= ::getpriority(PRIO_PROCESS, 0)) return false;   // 0: this thread
    struct {   // struct sched_attr, version 0 (glibc only recently declares it)
        std::uint32_t size, policy;
        std::uint64_t flags;
        std::int32_t  nice;
        std::uint32_t priority;
        std::uint64_t runtime, deadline, period;
    } attr{};
    attr.size  = sizeof attr;
    attr.flags = 1;   // SCHED_FLAG_RESET_ON_FORK
    attr.nice  = want;
    return ::syscall(SYS_sched_setattr, 0, &attr, 0) == 0;
#else
    return false;
#endif
}

}  // namespace mayag::platform
