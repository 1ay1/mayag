#pragma once
// mayag::platform::IosWindow -- a UIView's CAMetalLayer, drawn with Metal.
//
// The two threads and the port between them are phone.hpp's; the system's own is
// UIKit's main one. The program sleeps on a kqueue: the port's wake and the
// gestures' timer.
//
// iOS ends a process whose GPU work goes on in the background, so the shell
// calls surface_gone() as the app leaves, which returns once nothing draws. The
// device, its pipelines, the glyph atlas and the images stay: coming back costs
// a frame.

#include "../core/target.hpp"
#if MAYAG_WINDOW_UIKIT

#include "../backend/metal.hpp"
#include "../core/diag.hpp"
#include "../render/draw_list.hpp"
#include "concepts.hpp"
#include "latch.hpp"
#include "phone.hpp"

#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace mayag::platform {

namespace ios {

using phone::seconds;
/// UIKit's time (UITouch.timestamp, CADisplayLink) on seconds()' clock: the
/// first stands still while the phone sleeps, the second does not.
[[nodiscard]] inline double from_host(double t) noexcept { return seconds() - (backend::host_seconds() - t); }

/// A surface is a CAMetalLayer; a kqueue wakes the program, or a time does.
class Native {
  public:
    using Surface = id;
    static void keep(id o) { if (o != nullptr) (void)backend::mtl::msg<id>(o, backend::mtl::sel("retain")); }
    static void drop(id o) { if (o != nullptr) backend::mtl::msg<void>(o, backend::mtl::sel("release")); }

    Native() : queue_(::kqueue()) {
        (void)::fcntl(queue_, F_SETFD, FD_CLOEXEC);
        struct kevent e;
        EV_SET(&e, kWake, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        (void)::kevent(queue_, &e, 1, nullptr, 0, nullptr);
    }
    void wake() noexcept {
        struct kevent e;
        EV_SET(&e, kWake, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        (void)::kevent(queue_, &e, 1, nullptr, 0, nullptr);
    }
    /// The kqueue is readable at `at` (seconds()' clock); nothing: not by itself.
    void alarm(std::optional<double> at) noexcept {
        struct kevent e;
        if (at) {
            const double in = std::max(0.0, *at - seconds());
            EV_SET(&e, kAlarm, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS | NOTE_CRITICAL, static_cast<std::int64_t>(in * 1e9) + 1, nullptr);
        } else {
            EV_SET(&e, kAlarm, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);   // (none set: an error, and no matter)
        }
        (void)::kevent(queue_, &e, 1, nullptr, 0, nullptr);
    }
    void drain() noexcept {
        struct kevent got[4];
        const timespec none{};
        while (::kevent(queue_, nullptr, 0, got, 4, &none) == 4) {}
    }
    [[nodiscard]] int handle() const noexcept { return queue_; }

  private:
    static constexpr std::uintptr_t kWake = 1, kAlarm = 2;
    int queue_ = -1;
};

/// ...and the display's refreshes, which UIKit tells the main thread.
class Port : public phone::Port<Native>, public phone::Refresh {
  public:
    // ── the main thread ────────────────────────────────────────────────

    /// The display's refresh, by a CADisplayLink: when (seconds()' clock) and
    /// how long one lasts. False: none was asked for lately, the link may rest.
    bool refreshed(double at, double period) noexcept {
        lasts(static_cast<std::int64_t>(period * 1e9));
        began(static_cast<std::int64_t>(at * 1e9));
        if (asked_.exchange(false)) { idle_ = 0; return true; }
        if (++idle_ < kRestAfter) return true;
        idle_ = 0;
        running_.store(false);
        if (!asked_.load()) return false;
        running_.store(true);   // (asked for in between)
        return true;
    }

    // ── the program's ──────────────────────────────────────────────────

    void want_refresh() {
        asked_.store(true);
        if (!running_.exchange(true) && services.frames) services.frames();
    }

  private:
    static constexpr int kRestAfter = 12;   ///< refreshes nobody asked for before the link rests

    std::atomic<bool> asked_{false}, running_{false};
    int               idle_ = 0;   // the main thread's alone
};

/// The app's one port.
[[nodiscard]] inline Port& port() {
    static Port p;
    return p;
}

/// What the window keeps, besides what it does on every phone.
struct State : phone::State<Port, backend::MetalDevice> {
    using Pool = backend::mtl::AutoreleasePool;
    using Clock = std::chrono::steady_clock;

    id    drawn_on = nullptr;       ///< the layer `gpu` is attached to (a reference too)
    Clock::time_point retry_at{};   ///< a frame is owed, and when to try again
    LatchLearner latch;

    [[nodiscard]] static Port& port() { return ios::port(); }

    ~State() {
        gpu.reset();
        Port::drop(surface);
        Port::drop(drawn_on);
    }

    bool adopt(const Port::Now& now) {
        if (now.generation != generation) {
            if (now.surface == nullptr && attached) gpu->finish();   // (what was handed to the GPU is done before iOS hears that we are)
            Port::drop(std::exchange(surface, now.surface));
            generation = now.generation;
            if (surface != nullptr && attached) {
                if (surface == drawn_on) gpu->forget_screen();   // (back from the background: drawn whole)
                else lose();
            }
            had_frame = false;
            retry_at = surface != nullptr ? Clock::now() : Clock::time_point{};
            port().settled(generation);
        } else {
            Port::drop(now.surface);
        }
        return resize(now);
    }

    /// The refresh a frame handed over now is for, on Metal's clock; none
    /// while the display link rested, when that is a guess.
    [[nodiscard]] static backend::FrameTag aim() noexcept {
        const auto t = port().timing();
        if (!t || t->period.count() <= 0) return {};
        const double period = std::chrono::duration<double>(t->period).count();
        const double since = std::chrono::duration<double>(Clock::now() - t->vblank).count();
        if (since > 8.0 * period) return {};
        const double left = (std::floor(since / period) + 1.0) * period - since;
        return {.commit_s = backend::host_seconds(), .target_s = backend::host_seconds() + left};
    }
    void learn() {
        for (const auto& f : gpu->take_presented())
            if (f.presented_s > 0.0 && f.tag.target_s > 0.0) latch.frame(f.tag.target_s, f.submit_s, f.presented_s, port().period_s());
    }

    /// Asked for a drawable while the display holds them all, Metal blocks for a second.
    [[nodiscard]] bool may_ask(Clock::time_point now) const { return !attached || gpu->drawable_returned() || now >= retry_at + std::chrono::seconds{1}; }

    bool attach() {
        if (attached) return true;
        if (Clock::now() < retry_at) return false;
        gpu = std::make_unique<backend::MetalDevice>();
        gpu->set_transparent(transparent);
        if (!gpu->attach_layer(surface, dpi)) {
            ::mayag::diag::say("mayag: no Metal on this layer\n");
            gpu.reset();
            retry_at = Clock::now() + std::chrono::seconds{1};
            return false;
        }
        gpu->resize(size, dpi);
        Port::keep(surface);
        Port::drop(std::exchange(drawn_on, surface));
        attach_done();
        return true;
    }

    void woken() { port().drain(); }
    void book() { port().alarm(touch.next(port().period_s())); }
};

}  // namespace ios
namespace phone { using ios::port; }   // (for who does not ask which phone it is)

class IosWindow : public phone::Window<ios::State> {
    using State = ios::State;

  public:
    /// Waits for the app's first layer.
    [[nodiscard]] static std::optional<IosWindow> open(const WindowConfig& cfg) {
        IosWindow w;
        w.s_ = std::make_unique<State>();
        w.s_->transparent = cfg.transparent;
        const auto now = ios::port().wait_surface();
        if (now.closed) { ios::Port::drop(now.surface); return std::nullopt; }
        w.s_->adopt(now);
        return w;
    }

    IosWindow(IosWindow&&) noexcept = default;
    IosWindow& operator=(IosWindow&&) noexcept = default;

    /// The port's wake and the gestures' timer, as one descriptor.
    [[nodiscard]] int   fd() const noexcept { return ios::port().handle(); }

    void present(const DrawList& dl, Color<Srgb> clear) {
        if (!s_ || s_->surface == nullptr) return;
        State& s = *s_;
        const backend::mtl::AutoreleasePool pool;
        if (!s.attach()) return;
        s.learn();
        if (s.atlas_sync) s.atlas_sync(*s.gpu);
        if (s.had_frame && clear == s.last_clear && dl.same_as(s.last) && !s.gpu->needs_present()) {
            s.retry_at = {};
            ++s.skipped;
            return;
        }
        if (redraw_pending() && !s.may_ask(Clock::now())) return;
        s.retry_at = {};
        ios::port().want_refresh();
        switch (s.gpu->submit(dl, clear, State::aim(), s.had_frame ? &s.last : nullptr)) {
            case backend::MetalDevice::Submit::drawn: ++s.frames; break;
            case backend::MetalDevice::Submit::unchanged: ++s.skipped; break;
            case backend::MetalDevice::Submit::no_drawable: s.retry_at = Clock::now() + kRetry; return;   // (still owed)
        }
        s.last.assign_from(dl);
        s.last_clear = clear;
        s.had_frame = true;
    }

    [[nodiscard]] bool redraw_pending() const noexcept { return s_ && s_->surface != nullptr && s_->retry_at != Clock::time_point{}; }
    [[nodiscard]] bool wants_redraw() const noexcept {
        if (!redraw_pending()) return false;
        const auto now = Clock::now();
        return now >= s_->retry_at && s_->may_ask(now);
    }
    [[nodiscard]] std::chrono::nanoseconds redraw_poll() const noexcept { return kRetry; }
    /// The last frame is still on the GPU: another would only queue behind it.
    /// (Letting one more in filled the layer's three drawables, and nextDrawable
    /// held the main thread 6-9 ms a frame on an iPhone 13.)
    [[nodiscard]] bool frame_queue_full() const noexcept { return s_ && s_->attached && s_->gpu->busy(); }
    [[nodiscard]] std::optional<DisplayTiming> display_timing() const noexcept { return ios::port().timing(); }
    /// How long before a refresh a frame must be handed over to be on it, learned from those shown.
    [[nodiscard]] std::chrono::nanoseconds latch_margin() const noexcept {
        return std::chrono::nanoseconds{static_cast<std::int64_t>((s_ ? s_->latch.margin(ios::port().period_s()) : 0.0) * 1e9)};
    }
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> latch_misses() const noexcept { return s_ ? s_->latch.misses() : std::pair<std::uint64_t, std::uint64_t>{}; }

    /// (a presented drawable cannot be read back: shots are the simulator's)
    [[nodiscard]] std::vector<std::uint8_t> read_pixels() { return {}; }

    [[nodiscard]] static constexpr std::string_view renderer_name() noexcept { return "metal"; }

  private:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kRetry{16};

    IosWindow() = default;
};

static_assert(check_capabilities<IosWindow, caps<cap::event_fd, cap::counts_skipped_frames, cap::reports_queue_full, cap::latches_late,
                                                 cap::counts_latch_misses, cap::reports_display_timing,
                                                 cap::asks_for_redraw, cap::owes_redraw, cap::times_redraw, cap::knows_sight, cap::speaks,
                                                 cap::uploads_images, cap::takes_text_input>>());

}  // namespace mayag::platform

#endif  // MAYAG_WINDOW_UIKIT
