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
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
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
                ::AChoreographer_postFrameCallback64(c, [](std::int64_t ns, void* me) {
                    auto& v = *static_cast<Vsync*>(me);
                    v.posted_ = false;
                    v.asked_.store(false);
                    v.began(ns);
                }, this);
            }
            (void)::ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
        }
    }
    std::atomic<ALooper*>      looper_{nullptr};
    std::atomic<bool>          stop_{false}, asked_{true};
    bool                       posted_ = false;   // its thread's alone
    std::thread                thread_;
};

/// What the window keeps, besides what it does on every phone.
struct State : phone::State<Port, backend::VulkanDevice> {
    struct Pool {};   // (nothing to do an upload within)

    int   poll = -1, timer = -1;
    std::vector<DrawList::Range>    changed;   ///< of the list, since `last`
    std::vector<render::DamageBox>  damage;    ///< ...and of the picture
    bool  owed = false;
    Vsync vsync;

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
            owed = surface != nullptr;
            port().settled(generation);
        } else {
            Port::drop(now.surface);
        }
        return resize(now);
    }

    bool attach() {
        if (attached) return true;
        if (!gpu) gpu = std::make_unique<backend::VulkanDevice>();
        gpu->set_transparent(transparent);
        gpu->set_partial(true);
        if (!gpu->attach_android(surface, size, dpi)) {
            ::mayag::diag::say("mayag: no Vulkan on this surface\n");
            lose();
            return false;
        }
        attach_done();
        return true;
    }
    void lose() {
        phone::State<Port, backend::VulkanDevice>::lose();
        owed = surface != nullptr;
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
                ++s.skipped;
                return;
            }
            s.vsync.ask();
            const Vec2 px = s.gpu->swapchain_extent();
            const bool boxes = as_was && render::damage(dl, s.last, s.changed, static_cast<int>(px.x), static_cast<int>(px.y), s.damage);
            if (s.gpu->submit(dl, clear, s.had_frame ? &s.last : nullptr, s.had_frame ? &s.changed : nullptr, boxes ? &s.damage : nullptr)) {
                if (give != nullptr) s.last.swap_commands(*give);
                else s.last.assign_from(dl);
                s.last_clear = clear;
                s.had_frame = true;
                s.owed = false;
                ++s.frames;
                return;
            }
            s.owed = true;
            if (!s.gpu->lost()) return;   // not this time: wants_redraw() has it drawn again
            s.lose();
        }
    }

  public:
    /// Rows drawn before stay in the GPU's memory, and are drawn from there where they are now.
    [[nodiscard]] bool keeps_away() const noexcept { return s_ && s_->attached; }

    [[nodiscard]] bool wants_redraw() const noexcept { return s_ && s_->surface != nullptr && s_->owed; }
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
                                                     cap::reports_display_timing, cap::asks_for_redraw, cap::knows_sight, cap::speaks,
                                                     cap::uploads_images, cap::takes_text_input>>());

}  // namespace mayag::platform

#endif  // MAYAG_WINDOW_ANDROID
