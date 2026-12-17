#pragma once
// mayag/platform/macos_loop.hpp — Cocoa owns the main thread; jaal runs inside it.
//
// AppKit has to own the main thread's run loop: live resize, menu tracking
// and window dragging spin their own nested loops, and anything that waits
// elsewhere freezes during them. jaal's kernel never owns the thread (jaal
// D4), so on macOS the run loop drives the program (app.hpp embedded_app)
// from run loop sources, all in kCFRunLoopCommonModes so they keep firing
// inside those nested loops:
//
//   wake source    signalled from any thread by the kernel (a task or stream
//                  posted). CFRunLoopSourceSignal + CFRunLoopWakeUp are
//                  thread safe; an atomic flag coalesces bursts.
//   timer          one CFRunLoopTimer, re-armed to jaal's next deadline
//                  after every turn.
//   display link   CADisplayLink (macOS 14+) from the content view: vsync
//                  aligned, ProMotion aware, and paused unless something is
//                  animating. Older systems get a 60 Hz run loop timer.
//   signals        jaal's signal pipe, watched with a CFFileDescriptor.
//   notifications  window resize / backing-scale change, so a live resize
//                  redraws while AppKit is tracking it.
//
// Input arrives the plain way: the loop blocks in nextEventMatchingMask:
// (which runs the run loop and so services everything above), feeds each
// event to the window, lets AppKit have it with sendEvent:, then turns the
// program. Idle, the thread sleeps in mach_msg: no polling, 0% CPU.
//
// CoreFoundation is declared by hand for the same reason macos_window.hpp
// does it: Apple's headers need the blocks extension, which GCC lacks.

#include "macos_window.hpp"

#include <jaal/jaal.hpp>

#include <atomic>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <functional>
#include <optional>
#include <utility>

extern "C" {
typedef const void*                    CFTypeRef;
typedef const struct __CFString*       CFStringRef;
typedef const struct __CFAllocator*    CFAllocatorRef;
typedef struct __CFRunLoop*            CFRunLoopRef;
typedef struct __CFRunLoopSource*      CFRunLoopSourceRef;
typedef struct __CFRunLoopTimer*       CFRunLoopTimerRef;
typedef struct __CFFileDescriptor*     CFFileDescriptorRef;
typedef double                         CFAbsoluteTime;
typedef double                         CFTimeInterval;
typedef long                           CFIndex;
typedef unsigned long                  CFOptionFlags;
typedef unsigned long                  CFHashCode;
typedef unsigned char                  Boolean;

typedef struct {
    CFIndex     version;
    void*       info;
    const void* (*retain)(const void*);
    void        (*release)(const void*);
    CFStringRef (*copyDescription)(const void*);
    Boolean     (*equal)(const void*, const void*);
    CFHashCode  (*hash)(const void*);
    void        (*schedule)(void*, CFRunLoopRef, CFStringRef);
    void        (*cancel)(void*, CFRunLoopRef, CFStringRef);
    void        (*perform)(void*);
} CFRunLoopSourceContext;

typedef struct {
    CFIndex     version;
    void*       info;
    const void* (*retain)(const void*);
    void        (*release)(const void*);
    CFStringRef (*copyDescription)(const void*);
} CFRunLoopTimerContext;

typedef struct {
    CFIndex     version;
    void*       info;
    void*       (*retain)(void*);
    void        (*release)(void*);
    CFStringRef (*copyDescription)(void*);
} CFFileDescriptorContext;

typedef void (*CFRunLoopTimerCallBack)(CFRunLoopTimerRef, void*);
typedef void (*CFFileDescriptorCallBack)(CFFileDescriptorRef, CFOptionFlags, void*);

extern const CFStringRef kCFRunLoopCommonModes;

CFRunLoopRef       CFRunLoopGetMain(void);
void               CFRunLoopWakeUp(CFRunLoopRef);
CFRunLoopSourceRef CFRunLoopSourceCreate(CFAllocatorRef, CFIndex, CFRunLoopSourceContext*);
void               CFRunLoopSourceSignal(CFRunLoopSourceRef);
void               CFRunLoopSourceInvalidate(CFRunLoopSourceRef);
void               CFRunLoopAddSource(CFRunLoopRef, CFRunLoopSourceRef, CFStringRef);
CFRunLoopTimerRef  CFRunLoopTimerCreate(CFAllocatorRef, CFAbsoluteTime, CFTimeInterval,
                                        CFOptionFlags, CFIndex, CFRunLoopTimerCallBack,
                                        CFRunLoopTimerContext*);
void               CFRunLoopTimerSetNextFireDate(CFRunLoopTimerRef, CFAbsoluteTime);
void               CFRunLoopTimerSetTolerance(CFRunLoopTimerRef, CFTimeInterval);
void               CFRunLoopTimerInvalidate(CFRunLoopTimerRef);
void               CFRunLoopAddTimer(CFRunLoopRef, CFRunLoopTimerRef, CFStringRef);
CFAbsoluteTime     CFAbsoluteTimeGetCurrent(void);
CFFileDescriptorRef CFFileDescriptorCreate(CFAllocatorRef, int, Boolean, CFFileDescriptorCallBack,
                                           const CFFileDescriptorContext*);
void               CFFileDescriptorEnableCallBacks(CFFileDescriptorRef, CFOptionFlags);
void               CFFileDescriptorInvalidate(CFFileDescriptorRef);
CFRunLoopSourceRef CFFileDescriptorCreateRunLoopSource(CFAllocatorRef, CFFileDescriptorRef, CFIndex);
void               CFRelease(CFTypeRef);

// Exported by libobjc; what @autoreleasepool compiles to.
void* objc_autoreleasePoolPush(void);
void  objc_autoreleasePoolPop(void*);
}

namespace mayag::platform::cocoa {

/// The main run loop, set up to drive one program. Main thread only, except
/// wake(), which any thread may call.
class RunLoop {
  public:
    std::function<void()>       on_turn;      // fold, draw, re-arm
    std::function<void(double)> on_vsync;     // one display refresh, dt seconds
    std::function<void(int)>    on_signal;    // a jaal::sig, as int

    explicit RunLoop(MacWindow& w) : win_(w), rl_(CFRunLoopGetMain()) {
        // Wake source.
        CFRunLoopSourceContext sc{};
        sc.info = this;
        sc.perform = [](void* self) { static_cast<RunLoop*>(self)->woken(); };
        wake_ = CFRunLoopSourceCreate(nullptr, 0, &sc);
        CFRunLoopAddSource(rl_, wake_, kCFRunLoopCommonModes);

        // jaal deadline timer. Repeating with a huge interval so it stays
        // valid after it fires; every turn moves its fire date.
        CFRunLoopTimerContext tc{};
        tc.info = this;
        timer_ = CFRunLoopTimerCreate(nullptr, far_future(), kForever, 0, 0,
            [](CFRunLoopTimerRef, void* self) { static_cast<RunLoop*>(self)->turn(); }, &tc);
        // No coalescing slack: this timer IS the next frame of a spinner or a
        // late-latched draw. Measured: default tolerance fired 3 ms late
        // (p50); zero, 0.3 ms (the kernel still rounds the odd wake ~5 ms).
        CFRunLoopTimerSetTolerance(timer_, 0.0);
        CFRunLoopAddTimer(rl_, timer_, kCFRunLoopCommonModes);

        make_target();
        observe_window();
        make_display_link();
        make_photon_probe();
        make_pointer_probe();
        make_scroll_probe();
    }

    RunLoop(const RunLoop&)            = delete;
    RunLoop& operator=(const RunLoop&) = delete;

    ~RunLoop() {
        using namespace objc;
        if (link_ != nullptr) {
            msg<void>(link_, sel("invalidate"));
            link_ = nullptr;
        }
        if (target_ != nullptr) {
            id center = msg_cls<id>(objc_getClass("NSNotificationCenter"), sel("defaultCenter"));
            msg<void>(center, sel("removeObserver:"), target_);
            set_owner(target_, nullptr);
            msg<void>(target_, sel("release"));
        }
        if (probe_ != nullptr) { CFRunLoopTimerInvalidate(probe_); CFRelease(probe_); }
        if (pointer_probe_ != nullptr) { CFRunLoopTimerInvalidate(pointer_probe_); CFRelease(pointer_probe_); }
        if (fallback_ != nullptr) { CFRunLoopTimerInvalidate(fallback_); CFRelease(fallback_); }
        if (sig_src_ != nullptr) { CFRunLoopSourceInvalidate(sig_src_); CFRelease(sig_src_); }
        if (sig_fd_ != nullptr) { CFFileDescriptorInvalidate(sig_fd_); CFRelease(sig_fd_); }
        CFRunLoopTimerInvalidate(timer_);
        CFRelease(timer_);
        CFRunLoopSourceInvalidate(wake_);
        CFRelease(wake_);
    }

    // ── what embedded_app calls ─────────────────────────────────────────

    /// Any thread. Coalesced: one signal per burst until the loop runs it.
    void wake() noexcept {
        if (pending_.exchange(true, std::memory_order_acq_rel)) return;
        CFRunLoopSourceSignal(wake_);
        CFRunLoopWakeUp(rl_);
    }

    void arm(std::optional<std::chrono::nanoseconds> d) {
        CFRunLoopTimerSetNextFireDate(timer_, d ? CFAbsoluteTimeGetCurrent() +
                                                      std::chrono::duration<double>(*d).count()
                                                : far_future());
    }

    void frames(bool on) {
        using namespace objc;
        last_vsync_.reset();
        if (link_ != nullptr) {
            msg<void>(link_, sel("setPaused:"), static_cast<BOOL>(on ? NO : YES));
        } else if (fallback_ != nullptr) {
            CFRunLoopTimerSetNextFireDate(fallback_, on ? CFAbsoluteTimeGetCurrent() : far_future());
        }
    }

    /// The program is done: leave run() after the current callback.
    void stop() {
        using namespace objc;
        stopped_ = true;
        // nextEventMatchingMask: only returns for an event; post an empty one.
        id ev = msg_cls<id>(objc_getClass("NSEvent"),
            sel("otherEventWithType:location:modifierFlags:timestamp:windowNumber:"
                "context:subtype:data1:data2:"),
            static_cast<unsigned long>(15) /* ApplicationDefined */, CGPoint{0, 0},
            static_cast<unsigned long>(0), 0.0, static_cast<long>(0), static_cast<id>(nullptr),
            static_cast<short>(0), static_cast<long>(0), static_cast<long>(0));
        msg<void>(win_.ns_app(), sel("postEvent:atStart:"), ev, static_cast<BOOL>(YES));
    }

    /// Watch jaal's signal pipe (SIGINT, SIGTERM, ...).
    void watch_signals(int fd) {
        CFFileDescriptorContext fc{};
        fc.info = this;
        sig_fd_ = CFFileDescriptorCreate(nullptr, fd, false,
            [](CFFileDescriptorRef f, CFOptionFlags, void* self) {
                auto* rl = static_cast<RunLoop*>(self);
                if (rl->on_signal) rl->on_signal(-1);              // "drain the pipe"
                CFFileDescriptorEnableCallBacks(f, kReadCallBack);  // one-shot by design
            }, &fc);
        CFFileDescriptorEnableCallBacks(sig_fd_, kReadCallBack);
        sig_src_ = CFFileDescriptorCreateRunLoopSource(nullptr, sig_fd_, 0);
        CFRunLoopAddSource(rl_, sig_src_, kCFRunLoopCommonModes);
    }

    /// Block in AppKit until stop(). Everything else happens in callbacks.
    void run() {
        using namespace objc;
        id app = win_.ns_app();
        id distant = msg_cls<id>(objc_getClass("NSDate"), sel("distantFuture"));
        id mode = nsstring("kCFRunLoopDefaultMode");
        msg<void>(distant, sel("retain"));
        msg<void>(mode, sel("retain"));
        while (!stopped_) {
            void* pool = objc_autoreleasePoolPush();
            id ev = msg<id>(app, sel("nextEventMatchingMask:untilDate:inMode:dequeue:"),
                            any_event_mask, distant, mode, static_cast<BOOL>(YES));
            if (ev != nullptr && !stopped_) {
                win_.feed(ev);
                msg<void>(app, sel("sendEvent:"), ev);
                turn();
            }
            objc_autoreleasePoolPop(pool);
        }
        msg<void>(mode, sel("release"));
        msg<void>(distant, sel("release"));
    }

  private:
    static constexpr CFTimeInterval kForever = 1.0e10;
    static constexpr CFOptionFlags  kReadCallBack = 1;   // kCFFileDescriptorReadCallBack

    static CFAbsoluteTime far_future() { return CFAbsoluteTimeGetCurrent() + kForever; }

    void woken() {
        pending_.store(false, std::memory_order_release);   // before the turn: a
        turn();                                             // later wake re-signals
    }
    void turn() { if (!stopped_ && on_turn) on_turn(); }

    void vsync(double timestamp) {
        if (stopped_ || !on_vsync) return;
        const double dt = last_vsync_ ? timestamp - *last_vsync_ : 1.0 / 60.0;
        last_vsync_ = timestamp;
        on_vsync(dt);
    }

    // ── the Objective-C target for the display link and notifications ──
    //
    // Built once at runtime: NSObject subclass with an `owner` ivar pointing
    // back here, and two methods. No .mm file, mayag stays header-only.

    static void tick_imp(id self, SEL, id link) {
        if (auto* rl = owner(self)) {
            rl->vsync(objc::msg<double>(link, objc::sel("timestamp")));
        }
    }
    static void changed_imp(id self, SEL, id) {
        if (auto* rl = owner(self)) rl->turn();
    }
    static void fallback_imp(CFRunLoopTimerRef, void* self) {
        auto* rl = static_cast<RunLoop*>(self);
        rl->vsync(CFAbsoluteTimeGetCurrent());
    }

    static Class target_class() {
        static Class cls = [] {
            if (Class existing = objc_getClass("MayagRunLoopTarget")) return existing;
            Class c = objc_allocateClassPair(objc_getClass("NSObject"), "MayagRunLoopTarget", 0);
            class_addIvar(c, "mayag_owner", sizeof(void*), 3 /* log2 align */, "^v");
            class_addMethod(c, objc::sel("mayagTick:"), reinterpret_cast<IMP>(&tick_imp), "v@:@");
            class_addMethod(c, objc::sel("mayagChanged:"), reinterpret_cast<IMP>(&changed_imp), "v@:@");
            objc_registerClassPair(c);
            return c;
        }();
        return cls;
    }
    static std::ptrdiff_t owner_offset() {
        static const std::ptrdiff_t off =
            ivar_getOffset(class_getInstanceVariable(target_class(), "mayag_owner"));
        return off;
    }
    static RunLoop* owner(id obj) {
        return *reinterpret_cast<RunLoop**>(reinterpret_cast<char*>(obj) + owner_offset());
    }
    static void set_owner(id obj, RunLoop* rl) {
        *reinterpret_cast<RunLoop**>(reinterpret_cast<char*>(obj) + owner_offset()) = rl;
    }

    void make_target() {
        using namespace objc;
        target_ = msg<id>(msg_cls<id>(target_class(), sel("alloc")), sel("init"));
        set_owner(target_, this);
    }

    void observe_window() {
        using namespace objc;
        id center = msg_cls<id>(objc_getClass("NSNotificationCenter"), sel("defaultCenter"));
        for (const char* name : {"NSWindowDidResizeNotification",
                                 "NSWindowDidChangeBackingPropertiesNotification",
                                 "NSWindowDidChangeScreenNotification",
                                 "NSWindowDidChangeOcclusionStateNotification",
                                 "NSWindowDidDeminiaturizeNotification"}) {
            msg<void>(center, sel("addObserver:selector:name:object:"), target_,
                      sel("mayagChanged:"), nsstring(name), win_.ns_window());
        }
    }

    void make_display_link() {
        using namespace objc;
        id view = win_.ns_view();
        const SEL make = sel("displayLinkWithTarget:selector:");
        if (msg<BOOL>(view, sel("respondsToSelector:"), make)) {
            // macOS 14+: vsync of whatever display the view is on, follows it
            // across screens, and runs at ProMotion rates when asked.
            link_ = msg<id>(view, make, target_, sel("mayagTick:"));
            msg<void>(link_, sel("setPaused:"), static_cast<BOOL>(YES));
            id main = msg_cls<id>(objc_getClass("NSRunLoop"), sel("mainRunLoop"));
            msg<void>(link_, sel("addToRunLoop:forMode:"), main,
                      reinterpret_cast<id>(const_cast<void*>(static_cast<const void*>(kCFRunLoopCommonModes))));
        } else {
            CFRunLoopTimerContext tc{};
            tc.info = this;
            fallback_ = CFRunLoopTimerCreate(nullptr, far_future(), 1.0 / 60.0, 0, 0,
                                             &fallback_imp, &tc);
            CFRunLoopAddTimer(rl_, fallback_, kCFRunLoopCommonModes);
        }
    }

    // MAYAG_PHOTON_PROBE=N: post N real key presses (left arrow, down + up)
    // through the app's own event queue, every 137 ms -- a period that
    // drifts against any refresh rate, so the presses land at every phase of
    // the frame -- starting a second after launch. Each is an NSEvent
    // timestamped now, read by the same dispatch() as a user's key, so with
    // MAYAG_PHOTON=1 the meter reports input-to-photon on real presents,
    // with no accessibility permission and no other app involved.
    void make_photon_probe() {
        const char* e = std::getenv("MAYAG_PHOTON_PROBE");
        if (e == nullptr || std::atoi(e) <= 0) return;
        probe_left_ = std::atoi(e) * 2;   // a down and an up per press
        double delay = 1.0;               // N,seconds: when the first press comes
        if (const char* comma = std::strchr(e, ','); comma != nullptr) delay = std::max(0.05, std::atof(comma + 1));
        CFRunLoopTimerContext tc{};
        tc.info = this;
        probe_ = CFRunLoopTimerCreate(nullptr, CFAbsoluteTimeGetCurrent() + delay, 0.0685, 0, 0,
            [](CFRunLoopTimerRef, void* self) { static_cast<RunLoop*>(self)->probe(); }, &tc);
        CFRunLoopAddTimer(rl_, probe_, kCFRunLoopCommonModes);
    }
    void probe() {
        using namespace objc;
        if (probe_left_ <= 0) { CFRunLoopTimerInvalidate(probe_); return; }
        const bool down = probe_left_ % 2 == 0;
        --probe_left_;
        const double now = static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) * 1e-9;   // NSEvent's clock
        const long wnum = msg<long>(win_.ns_window(), sel("windowNumber"));
        // MAYAG_PHOTON_PROBE_KEY=keycode,flags,char: the key pressed (default
        // left arrow). A key the app answers itself measures the app alone,
        // without a shell's echo in the loop.
        unsigned short code = 123;
        unsigned long flags = 0xA00000;
        std::string ch = "\xEF\x9C\x82";   // U+F702 NSLeftArrowFunctionKey
        if (const char* k = std::getenv("MAYAG_PHOTON_PROBE_KEY")) {
            unsigned c = 0; unsigned long f = 0; char text[8] = {};
            if (std::sscanf(k, "%u,%lx,%7s", &c, &f, text) >= 2) { code = static_cast<unsigned short>(c); flags = f; if (text[0]) ch = text; }
        }
        id chars = nsstring(ch);
        id ev = msg_cls<id>(objc_getClass("NSEvent"),
            sel("keyEventWithType:location:modifierFlags:timestamp:windowNumber:context:characters:charactersIgnoringModifiers:isARepeat:keyCode:"),
            static_cast<unsigned long>(down ? 10 : 11), CGPoint{0, 0}, flags, now, wnum,
            static_cast<id>(nullptr), chars, chars, static_cast<BOOL>(NO), code);
        if (ev != nullptr) msg<void>(win_.ns_app(), sel("postEvent:atStart:"), ev, static_cast<BOOL>(NO));
    }

    // MAYAG_POINTER_PROBE=N[,seconds[,ms]]: post N real mouse moves, one every
    // 8 ms by default (a 125 Hz mouse), sweeping back and forth along
    // MAYAG_POINTER_PATH=x0,y0,x1,y1 (window points from the top-left; a
    // negative coordinate counts from the right / bottom edge) -- hovers
    // measured on real presents, with MAYAG_FRAMESTATS / MAYAG_PHOTON. The
    // window takes them as over itself whatever the real pointer does.
    void make_pointer_probe() {
        const char* e = std::getenv("MAYAG_POINTER_PROBE");
        if (e == nullptr || std::atoi(e) <= 0) return;
        pointer_left_ = std::atoi(e);
        double delay = 1.0, every_ms = 8.0;   // N,seconds,ms: when the first move comes, and how often
        if (const char* comma = std::strchr(e, ','); comma != nullptr) {
            delay = std::max(0.05, std::atof(comma + 1));
            if (const char* c2 = std::strchr(comma + 1, ','); c2 != nullptr) every_ms = std::max(1.0, std::atof(c2 + 1));
        }
        if (const char* p = std::getenv("MAYAG_POINTER_PATH"))
            (void)std::sscanf(p, "%lf,%lf,%lf,%lf", &pointer_path_[0], &pointer_path_[1], &pointer_path_[2], &pointer_path_[3]);
        win_.set_pointer_probe(true);
        CFRunLoopTimerContext tc{};
        tc.info = this;
        pointer_probe_ = CFRunLoopTimerCreate(nullptr, CFAbsoluteTimeGetCurrent() + delay, every_ms / 1000.0, 0, 0,
            [](CFRunLoopTimerRef, void* self) { static_cast<RunLoop*>(self)->pointer_probe(); }, &tc);
        CFRunLoopAddTimer(rl_, pointer_probe_, kCFRunLoopCommonModes);
    }
    void pointer_probe() {
        using namespace objc;
        if (pointer_left_ <= 0) { CFRunLoopTimerInvalidate(pointer_probe_); return; }
        const int k = pointer_left_--;
        const double t = std::fabs(static_cast<double>(k % 120) / 60.0 - 1.0);   // 0..1..0 over 120 moves
        const Vec2 sz = win_.size();
        const auto at = [&](double v, double extent) { return v < 0.0 ? extent + v : v; };
        const double x = at(pointer_path_[0], sz.x) + (at(pointer_path_[2], sz.x) - at(pointer_path_[0], sz.x)) * t;
        const double y = at(pointer_path_[1], sz.y) + (at(pointer_path_[3], sz.y) - at(pointer_path_[1], sz.y)) * t;
        const double now = static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) * 1e-9;
        const long wnum = msg<long>(win_.ns_window(), sel("windowNumber"));
        using Make = id (*)(id, SEL, unsigned long, CGPoint, unsigned long, double, long, id, long, long, float);
        id ev = reinterpret_cast<Make>(objc_msgSend)(
            reinterpret_cast<id>(objc_getClass("NSEvent")),
            sel("mouseEventWithType:location:modifierFlags:timestamp:windowNumber:context:eventNumber:clickCount:pressure:"),
            5ul /* mouseMoved */, CGPoint{x, static_cast<double>(sz.y) - y}, 0ul, now, wnum,
            static_cast<id>(nullptr), 0l, 0l, 0.0f);
        if (ev != nullptr) msg<void>(win_.ns_app(), sel("postEvent:atStart:"), ev, static_cast<BOOL>(NO));
    }

    // MAYAG_SCROLL_PROBE=N[,seconds[,ms[,px]]]: N trackpad scroll steps, one
    // every 8 ms by default (a trackpad's report rate), at the window's
    // centre: a swipe up through history and back, its speed rising and
    // falling as a finger's does, peaking at `px` (default 14) points a step.
    // Pixel-exact (precise) deltas, so the content follows each step as it
    // would a finger -- scrolling measured on real presents, with
    // MAYAG_FRAMESTATS / MAYAG_PHOTON.
    void make_scroll_probe() {
        const char* e = std::getenv("MAYAG_SCROLL_PROBE");
        if (e == nullptr || std::atoi(e) <= 0) return;
        scroll_left_ = scroll_total_ = std::atoi(e);
        double delay = 1.0, every_ms = 8.0;
        if (const char* c1 = std::strchr(e, ','); c1 != nullptr) {
            delay = std::max(0.05, std::atof(c1 + 1));
            if (const char* c2 = std::strchr(c1 + 1, ','); c2 != nullptr) {
                every_ms = std::max(1.0, std::atof(c2 + 1));
                if (const char* c3 = std::strchr(c2 + 1, ','); c3 != nullptr) scroll_px_ = std::max(0.1, std::atof(c3 + 1));
            }
        }
        CFRunLoopTimerContext tc{};
        tc.info = this;
        scroll_probe_ = CFRunLoopTimerCreate(nullptr, CFAbsoluteTimeGetCurrent() + delay, every_ms / 1000.0, 0, 0,
            [](CFRunLoopTimerRef, void* self) { static_cast<RunLoop*>(self)->scroll_probe(); }, &tc);
        CFRunLoopAddTimer(rl_, scroll_probe_, kCFRunLoopCommonModes);
    }
    void scroll_probe() {
        if (scroll_left_ <= 0) { CFRunLoopTimerInvalidate(scroll_probe_); return; }
        const int k = scroll_total_ - scroll_left_--;
        // one period of a sine over 240 steps: up into history, then back down
        const double v = scroll_px_ * std::sin(6.283185307179586 * static_cast<double>(k % 240) / 240.0);
        const Vec2 sz = win_.size();
        win_.inject(ScrollEvent{Vec2{0.0f, static_cast<float>(v)}, Vec2{sz.x * 0.5f, sz.y * 0.5f}, Mods{}, false, true});
        turn();
    }

    MacWindow&               win_;
    CFRunLoopRef             rl_ = nullptr;
    CFRunLoopSourceRef       wake_ = nullptr;
    CFRunLoopTimerRef        timer_ = nullptr;
    CFRunLoopTimerRef        fallback_ = nullptr;
    CFRunLoopTimerRef        probe_ = nullptr;     ///< MAYAG_PHOTON_PROBE
    int                      probe_left_ = 0;
    CFRunLoopTimerRef        pointer_probe_ = nullptr;   ///< MAYAG_POINTER_PROBE
    int                      pointer_left_ = 0;
    double                   pointer_path_[4] = {-6.0, 40.0, -6.0, -40.0};   ///< default: down the right edge (a scrollbar)
    CFRunLoopTimerRef        scroll_probe_ = nullptr;    ///< MAYAG_SCROLL_PROBE
    int                      scroll_left_ = 0, scroll_total_ = 0;
    double                   scroll_px_ = 14.0;
    CFFileDescriptorRef      sig_fd_ = nullptr;
    CFRunLoopSourceRef       sig_src_ = nullptr;
    id                       target_ = nullptr;
    id                       link_ = nullptr;
    std::atomic<bool>        pending_{false};
    bool                     stopped_ = false;
    std::optional<double>    last_vsync_;
};

}  // namespace mayag::platform::cocoa
