#pragma once
// mayag::platform::AndroidWindow -- an Activity's surface, drawn with Vulkan.
//
// The two threads and the port between them are phone.hpp's; the system's own is
// the Activity's (Java's UI thread).
//
// Android takes the surface away whenever the app leaves the screen. The GPU
// device, its pipelines, the glyph atlas and the images stay: coming back costs
// a swapchain.

#include "../core/target.hpp"
#if MAYAG_WINDOW_ANDROID

#include "../backend/vulkan.hpp"
#include "../core/diag.hpp"
#include "../render/damage.hpp"
#include "../render/draw_list.hpp"
#include "concepts.hpp"
#include "phone.hpp"

#include <android/choreographer.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace mayag::platform {

namespace android {

/// A surface is an ANativeWindow, which counts its references; an eventfd wakes the program.
class Native {
  public:
    using Surface = ANativeWindow*;
    static void keep(Surface w) { if (w != nullptr) ::ANativeWindow_acquire(w); }
    static void drop(Surface w) { if (w != nullptr) ::ANativeWindow_release(w); }
    void wake() noexcept {
        const std::uint64_t one = 1;
        (void)!::write(wake_, &one, sizeof one);
    }
    [[nodiscard]] int handle() const noexcept { return wake_; }

  private:
    int wake_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
};
using Port = phone::Port<Native>;

/// The app's one port: the process has one Activity.
[[nodiscard]] inline Port& port() {
    static Port p;
    return p;
}

/// When the display refreshes: Android tells it to a thread with a looper, so
/// one waits for it here. Asked for once a frame, asleep otherwise.
class Vsync : public phone::Refresh {
  public:
    Vsync() : thread_([this] { run(); }) {}
    Vsync(const Vsync&) = delete;
    Vsync& operator=(const Vsync&) = delete;
    ~Vsync() {
        stop_.store(true);
        while (looper_.load() == nullptr) std::this_thread::yield();
        ::ALooper_wake(looper_.load());
        thread_.join();
    }
    void ask() noexcept {
        if (asked_.exchange(true)) return;
        if (ALooper* l = looper_.load(); l != nullptr) ::ALooper_wake(l);
    }

  private:
    /// Android 13 and newer say when a frame begun now would be on the glass: the
    /// display's own grid. (When this is called is not: it keeps the compositor's
    /// hours, a third of a refresh off, and moves with them.)
    struct Timeline {
        void (*post)(AChoreographer*, void (*)(const AChoreographerFrameCallbackData*, void*), void*) = nullptr;
        std::size_t (*preferred)(const AChoreographerFrameCallbackData*) = nullptr;
        std::int64_t (*shows)(const AChoreographerFrameCallbackData*, std::size_t) = nullptr;
        std::int64_t (*began)(const AChoreographerFrameCallbackData*) = nullptr;
        Timeline() {
            void* const lib = ::dlopen("libandroid.so", RTLD_NOW);
            if (lib == nullptr) return;
            preferred = reinterpret_cast<decltype(preferred)>(::dlsym(lib, "AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex"));
            shows = reinterpret_cast<decltype(shows)>(::dlsym(lib, "AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos"));
            began = reinterpret_cast<decltype(began)>(::dlsym(lib, "AChoreographerFrameCallbackData_getFrameTimeNanos"));
            if (preferred != nullptr && shows != nullptr && began != nullptr)
                post = reinterpret_cast<decltype(post)>(::dlsym(lib, "AChoreographer_postVsyncCallback"));
        }
    };
    void refreshed(std::int64_t ns) noexcept {
        posted_ = false;
        asked_.store(false);
        began(ns);
    }
    void run() {
        ALooper* l = ::ALooper_prepare(0);
        ::ALooper_acquire(l);
        AChoreographer* c = ::AChoreographer_getInstance();
        ::AChoreographer_registerRefreshRateCallback(c, [](std::int64_t ns, void* me) {
            static_cast<Vsync*>(me)->lasts(ns);
        }, this);
        looper_.store(l);
        while (!stop_.load()) {
            if (asked_.load() && !posted_) {
                posted_ = true;
                if (timeline_.post != nullptr)
                    timeline_.post(c, [](const AChoreographerFrameCallbackData* d, void* me) {
                        auto& v = *static_cast<Vsync*>(me);
                        const std::int64_t now = v.timeline_.began(d), shows = v.timeline_.shows(d, v.timeline_.preferred(d));
                        const auto period = static_cast<std::int64_t>(v.period_s() * 1e9 + 0.5);
                        // the newest refresh that has been
                        v.refreshed(shows > now && period > 0 ? shows - (shows - now + period - 1) / period * period : now);
                    }, this);
                else
                    ::AChoreographer_postFrameCallback64(c, [](std::int64_t ns, void* me) { static_cast<Vsync*>(me)->refreshed(ns); }, this);
            }
            (void)::ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
        }
    }
    std::atomic<ALooper*>      looper_{nullptr};
    std::atomic<bool>          stop_{false}, asked_{true};
    bool                       posted_ = false;   // its thread's alone
    Timeline                   timeline_;
    std::thread                thread_;
};

/// What the program's thread spends on a frame, told to Android (13 and newer),
/// which clocks the core by it. Untold, a thread that sleeps between frames looks
/// idle: on a Pixel 6a it was run at about a third of the clock.
class Pace {
  public:
    Pace() = default;
    Pace(const Pace&) = delete;
    Pace& operator=(const Pace&) = delete;
    ~Pace() { if (session_ != nullptr) close_(session_); }

    /// A frame was drawn, by the thread that draws them all.
    void drew(double period_s) noexcept {
        const std::int64_t used = lap(), due = static_cast<std::int64_t>(period_s * 0.5e9);   // (the other half is the GPU's)
        if (!std::exchange(tried_, true)) return open(due);
        if (session_ == nullptr || used <= 0) return;
        if (due != std::exchange(due_, due)) (void)retarget_(session_, due);
        (void)report_(session_, used);
    }
    /// Nothing had changed: what that took is not the next frame's.
    void skipped() noexcept { (void)lap(); }

  private:
    struct Session;
    /// The thread's own time since the last one: its waits are not work a faster core would shorten.
    std::int64_t lap() noexcept {
        timespec t{};
        (void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        const std::int64_t now = std::int64_t{t.tv_sec} * 1'000'000'000 + t.tv_nsec;
        return now - std::exchange(at_, now);
    }
    void open(std::int64_t due) noexcept {
        void* const lib = ::dlopen("libandroid.so", RTLD_NOW);
        if (lib == nullptr) return;
        const auto manager = reinterpret_cast<void* (*)()>(::dlsym(lib, "APerformanceHint_getManager"));
        const auto create = reinterpret_cast<Session* (*)(void*, const std::int32_t*, std::size_t, std::int64_t)>(::dlsym(lib, "APerformanceHint_createSession"));
        retarget_ = reinterpret_cast<int (*)(Session*, std::int64_t)>(::dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
        report_ = reinterpret_cast<int (*)(Session*, std::int64_t)>(::dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
        close_ = reinterpret_cast<void (*)(Session*)>(::dlsym(lib, "APerformanceHint_closeSession"));
        if (manager == nullptr || create == nullptr || retarget_ == nullptr || report_ == nullptr || close_ == nullptr) return;
        const std::int32_t me = ::gettid();
        if (void* const m = manager(); m != nullptr) session_ = create(m, &me, 1, due_ = due);
    }

    Session* session_ = nullptr;
    int  (*retarget_)(Session*, std::int64_t) = nullptr;
    int  (*report_)(Session*, std::int64_t) = nullptr;
    void (*close_)(Session*) = nullptr;
    std::int64_t at_ = 0, due_ = 0;
    bool tried_ = false;
};

/// What the window keeps, besides what it does on every phone.
struct State : phone::State<Port, backend::VulkanDevice> {
    struct Pool {};   // (nothing to do an upload within)
    using Clock = std::chrono::steady_clock;

    int   poll = -1, timer = -1;
    std::vector<DrawList::Range>    changed;   ///< of the list, since `last`
    std::vector<render::DamageBox>  damage;    ///< ...and of the picture
    Clock::time_point retry_at{};              ///< a frame is owed, and when to try again
    Vsync vsync;
    Pace  pace;

    [[nodiscard]] static Port& port() { return android::port(); }

    ~State() {
        gpu.reset();
        Port::drop(surface);
        if (poll >= 0) ::close(poll);
        if (timer >= 0) ::close(timer);
    }

    bool adopt(const Port::Now& now) {
        if (now.generation != generation) {
            if (attached) gpu->detach_surface();
            attached = had_frame = false;
            Port::drop(std::exchange(surface, now.surface));
            generation = now.generation;
            retry_at = surface != nullptr ? Clock::now() : Clock::time_point{};
            port().settled(generation);
        } else {
            Port::drop(now.surface);
        }
        return resize(now);
    }

    bool attach() {
        if (attached) return true;
        if (Clock::now() < retry_at) return false;
        if (!gpu) gpu = std::make_unique<backend::VulkanDevice>();
        gpu->set_transparent(transparent);
        gpu->set_partial(true);
        if (!gpu->attach_android(surface, size, dpi)) {
            ::mayag::diag::say("mayag: no Vulkan on this surface\n");
            lose();
            retry_at = Clock::now() + std::chrono::seconds{1};
            return false;
        }
        attach_done();
        return true;
    }
    void lose() {
        phone::State<Port, backend::VulkanDevice>::lose();
        retry_at = surface != nullptr ? Clock::now() : Clock::time_point{};
    }

    void woken() {
        std::uint64_t n = 0;
        (void)!::read(port().handle(), &n, sizeof n);
        (void)!::read(timer, &n, sizeof n);
    }
    void book() {
        itimerspec t{};
        if (const auto at = touch.next(vsync.period_s()); at) {
            const auto ns = static_cast<std::int64_t>(*at * 1e9);
            t.it_value.tv_sec = static_cast<time_t>(ns / 1'000'000'000);
            t.it_value.tv_nsec = static_cast<long>(ns % 1'000'000'000);
            if (ns <= 0) t.it_value.tv_nsec = 1;
        }
        (void)::timerfd_settime(timer, TFD_TIMER_ABSTIME, &t, nullptr);
    }
};

}  // namespace android
namespace phone { using android::port; }   // (for who does not ask which phone it is)

class AndroidWindow : public phone::Window<android::State> {
    using State = android::State;

  public:
    /// Waits for the Activity's first surface.
    [[nodiscard]] static std::optional<AndroidWindow> open(const WindowConfig& cfg) {
        AndroidWindow w;
        w.s_ = std::make_unique<State>();
        State& s = *w.s_;
        s.transparent = cfg.transparent;
        s.gpu = std::make_unique<backend::VulkanDevice>();
        (void)s.gpu->prepare();   // (what takes long, before there is anything to draw on)
        const auto now = android::port().wait_surface();
        if (now.closed) { android::Port::drop(now.surface); return std::nullopt; }
        s.poll = ::epoll_create1(EPOLL_CLOEXEC);
        s.timer = ::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        for (const int fd : {android::port().handle(), s.timer}) {
            epoll_event e{};
            e.events = EPOLLIN;
            e.data.fd = fd;
            if (::epoll_ctl(s.poll, EPOLL_CTL_ADD, fd, &e) != 0) return std::nullopt;
        }
        s.adopt(now);
        return w;
    }

    AndroidWindow(AndroidWindow&&) noexcept = default;
    AndroidWindow& operator=(AndroidWindow&&) noexcept = default;

    /// The port's wake and the gestures' timer, as one descriptor.
    [[nodiscard]] int   fd() const noexcept { return s_ ? s_->poll : -1; }

    void present(const DrawList& dl, Color<Srgb> clear) { draw(dl, clear, nullptr); }
    /// The caller is done with `dl`: the frame is kept by trading storage with it.
    void present(DrawList&& dl, Color<Srgb> clear) { draw(dl, clear, &dl); }

  private:
    void draw(const DrawList& dl, Color<Srgb> clear, DrawList* give) {
        if (!s_ || s_->surface == nullptr) return;
        State& s = *s_;
        for (int tries = 0; tries < 2; ++tries) {
            if (!s.attach()) return;
            if (s.atlas_sync) s.atlas_sync(*s.gpu);
            // One comparison says whether anything changed, what of the list to send and where to draw.
            if (s.had_frame) dl.diff(s.last, s.changed);
            const bool as_was = s.had_frame && clear == s.last_clear && !s.gpu->needs_present();   // (a new glyph, a picture's pixels: more than the list tells)
            if (as_was && s.changed.empty() && dl.size() == s.last.size() && dl.same_batches(s.last)) {
                s.retry_at = {};
                ++s.skipped;
                s.pace.skipped();
                return;
            }
            s.vsync.ask();
            // The compositor has all the images (nobody looks any more, and the surface is about to go): no
            // waiting for one without end, or the system's thread waits for us in surface_gone(), which is what
            // gives them back.
            if (!s.gpu->begin()) {
                if (s.gpu->lost()) { s.lose(); continue; }
                s.retry_at = State::Clock::now() + kRetry;
                return;
            }
            const Vec2 px = s.gpu->swapchain_extent();
            const bool boxes = as_was && !s.gpu->needs_present() && render::damage(dl, s.last, s.changed, static_cast<int>(px.x), static_cast<int>(px.y), s.damage, backend::VulkanDevice::kParts);
            if (s.gpu->submit(dl, clear, s.had_frame ? &s.last : nullptr, s.had_frame ? &s.changed : nullptr, boxes ? &s.damage : nullptr)) {
                if (give != nullptr) s.last.swap_commands(*give);
                else s.last.assign_from(dl);
                s.last_clear = clear;
                s.had_frame = true;
                s.retry_at = {};
                ++s.frames;
                s.pace.drew(s.vsync.period_s());
                return;
            }
            if (!s.gpu->lost()) { s.retry_at = State::Clock::now() + kRetry; return; }   // not this time: wants_redraw() has it drawn again
            s.lose();
        }
        s.retry_at = State::Clock::now() + std::chrono::seconds{1};   // (a new one was lost as well: not made anew all the time)
    }
    static constexpr std::chrono::milliseconds kRetry{16};

  public:
    /// Rows drawn before stay in the GPU's memory, and are drawn from there where they are now.
    [[nodiscard]] bool keeps_away() const noexcept { return s_ && s_->attached; }

    [[nodiscard]] bool redraw_pending() const noexcept { return s_ && s_->surface != nullptr && s_->retry_at != State::Clock::time_point{}; }
    [[nodiscard]] bool wants_redraw() const noexcept { return redraw_pending() && State::Clock::now() >= s_->retry_at; }
    [[nodiscard]] std::chrono::nanoseconds redraw_poll() const noexcept { return kRetry; }
    [[nodiscard]] bool replaces_queued_frames() const noexcept { return s_ && s_->attached && s_->gpu->replaces_queued(); }
    [[nodiscard]] std::optional<DisplayTiming> display_timing() const noexcept { return s_ ? s_->vsync.timing() : std::nullopt; }

    [[nodiscard]] std::vector<std::uint8_t> read_pixels() {
        std::vector<std::uint8_t> px;
        if (s_ && s_->attached) (void)s_->gpu->read_swapchain(px);
        return px;
    }

    [[nodiscard]] const char* device_name() const noexcept { return s_ && s_->attached ? s_->gpu->device_name() : nullptr; }
    [[nodiscard]] static constexpr std::string_view renderer_name() noexcept { return "vulkan"; }

  private:
    AndroidWindow() = default;
};

static_assert(check_capabilities<AndroidWindow, caps<cap::event_fd, cap::replaces_queued_frames, cap::counts_skipped_frames,
                                                     cap::reports_display_timing, cap::asks_for_redraw, cap::owes_redraw, cap::times_redraw, cap::knows_sight, cap::speaks,
                                                     cap::uploads_images, cap::takes_text_input>>());

}  // namespace mayag::platform

#endif  // MAYAG_WINDOW_ANDROID
