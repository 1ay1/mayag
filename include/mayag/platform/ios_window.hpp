#pragma once
// mayag::platform::IosWindow -- a UIView's CAMetalLayer, drawn with Metal.
//
// Two threads, as on Android (android_window.hpp). UIKit's main thread gives
// what iOS says to ios::Port: a layer came, changed or goes, a touch, a key,
// text. The program runs on a thread of its own, which owns this window, sleeps
// in jaal's reactor on one descriptor (a kqueue: the port's wake and the
// gestures' timer) and draws.
//
// iOS ends a process whose GPU work goes on in the background, so the shell
// calls surface_gone() as the app leaves, which returns once nothing draws. The
// device, its pipelines, the glyph atlas and the images stay: coming back costs
// a frame.

#include "../core/target.hpp"
#if MAYAG_WINDOW_UIKIT

#include "../backend/metal.hpp"
#include "../backend/software.hpp"
#include "../core/diag.hpp"
#include "../core/event.hpp"
#include "../render/draw_list.hpp"
#include "concepts.hpp"
#include "images.hpp"
#include "latch.hpp"
#include "touch.hpp"
#include "types.hpp"

#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mayag::platform {

namespace ios {

[[nodiscard]] inline double seconds() noexcept {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
/// UIKit's time (UITouch.timestamp, CADisplayLink) on seconds()' clock: the
/// first stands still while the phone sleeps, the second does not.
[[nodiscard]] inline double from_host(double t) noexcept { return seconds() - (backend::host_seconds() - t); }

/// What the program asks of the app's UIKit side. Called on the program's
/// thread; set before the program is started.
struct Services {
    std::function<void(std::string)> set_clipboard;
    std::function<std::string()>     get_clipboard;
    std::function<void(bool, Rect)>  text_input;   ///< something takes text, and where its caret is (px)
    std::function<void()>            held;         ///< a hold began: a tick under the finger
    std::function<void(std::vector<a11y::Spoken>, float)> speak;   ///< what is on the screen now, and px per logical px
    std::function<void()>            frames;       ///< refreshes are wanted again (Port::refreshed)
};

/// Between the two threads.
class Port {
  public:
    Services services;
    std::atomic<bool> listened{false};   ///< VoiceOver is on

    Port() : queue_(::kqueue()) {
        (void)::fcntl(queue_, F_SETFD, FD_CLOEXEC);
        struct kevent e;
        EV_SET(&e, kWake, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        (void)::kevent(queue_, &e, 1, nullptr, 0, nullptr);
    }
    Port(const Port&) = delete;
    Port& operator=(const Port&) = delete;

    // ── the main thread ────────────────────────────────────────────────

    /// A CAMetalLayer to draw on, or its new size. The port keeps a reference.
    void surface(id layer, int px_w, int px_h, float dpi) {
        {
            std::lock_guard lk{mu_};
            if (layer != layer_) {
                drop(std::exchange(layer_, keep(layer)));
                ++generation_;
            }
            px_w_ = px_w;
            px_h_ = px_h;
            dpi_ = dpi;
        }
        came_.notify_all();
        wake();
    }
    /// What the system draws over it, px (`keyboard`: from the bottom).
    void safe_area(int left, int top, int right, int bottom, int keyboard) {
        {
            std::lock_guard lk{mu_};
            const Px now{left, top, right, bottom, keyboard};
            if (now == safe_) return;
            safe_ = now;
        }
        wake();
    }
    /// The app leaves the screen: returns once nothing draws any more.
    void surface_gone() {
        std::unique_lock lk{mu_};
        if (layer_ == nullptr) return;
        drop(std::exchange(layer_, nullptr));
        const auto mine = ++generation_;
        wake();
        came_.wait_for(lk, std::chrono::seconds{1}, [&] { return settled_ >= mine || closed_; });
    }
    void push(Event e) {
        { std::lock_guard lk{mu_}; events_.push_back(In{std::move(e)}); }
        wake();
    }
    void touch(const TouchInput& t) {
        { std::lock_guard lk{mu_}; events_.push_back(In{t}); }
        wake();
    }
    void close() {
        { std::lock_guard lk{mu_}; closed_ = true; }
        came_.notify_all();
        wake();
    }
    void wake() noexcept {
        struct kevent e;
        EV_SET(&e, kWake, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        (void)::kevent(queue_, &e, 1, nullptr, 0, nullptr);
    }
    /// The display's refresh, by a CADisplayLink: when (seconds()' clock) and
    /// how long one lasts. False: none was asked for lately, the link may rest.
    bool refreshed(double at, double period) noexcept {
        at_.store(static_cast<std::int64_t>(at * 1e9), std::memory_order_relaxed);
        if (period > 0.0) period_.store(static_cast<std::int64_t>(period * 1e9), std::memory_order_relaxed);
        seq_.fetch_add(1, std::memory_order_release);
        if (asked_.exchange(false)) { idle_ = 0; return true; }
        if (++idle_ < kRestAfter) return true;
        idle_ = 0;
        running_.store(false);
        if (!asked_.load()) return false;
        running_.store(true);   // (asked for in between)
        return true;
    }

    // ── the program's ──────────────────────────────────────────────────

    using In = std::variant<Event, TouchInput>;
    struct Px { int left = 0, top = 0, right = 0, bottom = 0, keyboard = 0; friend bool operator==(const Px&, const Px&) = default; };
    struct Now {
        id            layer = nullptr;   ///< with a reference for the taker
        std::uint64_t generation = 0;
        int           px_w = 0, px_h = 0;
        float         dpi = 1.0f;
        bool          closed = false;
        Px            safe{};
    };
    [[nodiscard]] Now wait_surface() {
        std::unique_lock lk{mu_};
        came_.wait(lk, [&] { return (layer_ != nullptr && px_w_ > 0 && px_h_ > 0) || closed_; });
        return now_locked();
    }
    [[nodiscard]] Now take(std::vector<In>& in) {
        std::lock_guard lk{mu_};
        in.swap(events_);
        return now_locked();
    }
    void settled(std::uint64_t generation) {
        { std::lock_guard lk{mu_}; settled_ = generation; }
        came_.notify_all();
    }
    void want_refresh() {
        asked_.store(true);
        if (!running_.exchange(true) && services.frames) services.frames();
    }
    [[nodiscard]] std::optional<DisplayTiming> timing() const noexcept {
        const auto seq = seq_.load(std::memory_order_acquire);
        if (seq == 0) return std::nullopt;
        return DisplayTiming{std::chrono::steady_clock::time_point{std::chrono::nanoseconds{at_.load(std::memory_order_relaxed)}},
                             std::chrono::nanoseconds{period_.load(std::memory_order_relaxed)}, seq};
    }
    [[nodiscard]] double period_s() const noexcept { return static_cast<double>(period_.load(std::memory_order_relaxed)) * 1e-9; }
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

    static id keep(id o) { return o != nullptr ? backend::mtl::msg<id>(o, backend::mtl::sel("retain")) : nullptr; }
    static void drop(id o) { if (o != nullptr) backend::mtl::msg<void>(o, backend::mtl::sel("release")); }

  private:
    static constexpr std::uintptr_t kWake = 1, kAlarm = 2;
    static constexpr int kRestAfter = 12;   ///< refreshes nobody asked for before the link rests

    [[nodiscard]] Now now_locked() { return Now{keep(layer_), generation_, px_w_, px_h_, dpi_, closed_, safe_}; }

    std::mutex mu_;
    std::condition_variable came_;
    std::vector<In> events_;
    id             layer_ = nullptr;
    std::uint64_t  generation_ = 0, settled_ = 0;
    int            px_w_ = 0, px_h_ = 0;
    float          dpi_ = 1.0f;
    bool           closed_ = false;
    Px             safe_{};
    int            queue_ = -1;
    std::atomic<std::int64_t>  at_{0}, period_{16'666'667};
    std::atomic<std::uint64_t> seq_{0};
    std::atomic<bool>          asked_{false}, running_{false};
    int                        idle_ = 0;   // the main thread's alone
};

/// The app's one port.
[[nodiscard]] inline Port& port() {
    static Port p;
    return p;
}

}  // namespace ios

class IosWindow {
  public:
    /// Waits for the app's first layer.
    [[nodiscard]] static std::optional<IosWindow> open(const WindowConfig& cfg) {
        IosWindow w;
        w.s_ = std::make_unique<State>();
        w.s_->transparent = cfg.transparent;
        const auto now = ios::port().wait_surface();
        if (now.closed) { ios::Port::drop(now.layer); return std::nullopt; }
        w.s_->adopt(now);
        return w;
    }

    IosWindow(IosWindow&&) noexcept = default;
    IosWindow& operator=(IosWindow&&) noexcept = default;

    void close() { if (s_) s_->open = false; }
    [[nodiscard]] bool  is_open() const noexcept { return s_ && s_->open; }
    [[nodiscard]] Vec2  size() const noexcept { return s_ ? s_->size : Vec2{}; }
    [[nodiscard]] float dpi_scale() const noexcept { return s_ ? s_->dpi : 1.0f; }
    /// The port's wake and the gestures' timer, as one descriptor.
    [[nodiscard]] int   fd() const noexcept { return ios::port().handle(); }

    [[nodiscard]] std::vector<Event> dispatch() {
        std::vector<Event> out;
        if (!s_) return out;
        State& s = *s_;
        ios::port().drain();
        s.in.clear();
        const auto now = ios::port().take(s.in);
        if (now.closed) s.open = false;
        // (the first batch always says the size: a program lays itself out by the event)
        const bool resized = s.adopt(now);
        if (!std::exchange(s.told, true) || resized) out.emplace_back(ResizeEvent{.size = s.size, .dpi_scale = s.dpi, .safe = s.safe_area()});
        for (auto& in : s.in) {
            if (auto* e = std::get_if<Event>(&in)) out.push_back(std::move(*e));
            else {
                TouchInput t = std::get<TouchInput>(in);   // (from pixels: only this thread knows the scale in use)
                for (auto& p : t.points) p.at = Vec2{p.at.x / s.dpi, p.at.y / s.dpi};
                s.touch.tick(t.time, out);   // a hold that came due before this touch
                s.touch.feed(t, out);
            }
        }
        s.touch.tick(ios::seconds(), out);
        if (s.touch.take_held() && ios::port().services.held) ios::port().services.held();
        ios::port().alarm(s.touch.next(ios::port().period_s()));
        return out;
    }

    void present(const DrawList& dl, Color<Srgb> clear) {
        if (!s_ || s_->layer == nullptr) return;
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

    /// Nobody sees it: the app is in the background, or the screen is off.
    [[nodiscard]] bool out_of_sight() const noexcept { return !s_ || s_->layer == nullptr; }
    [[nodiscard]] bool redraw_pending() const noexcept { return s_ && s_->layer != nullptr && s_->retry_at != Clock::time_point{}; }
    [[nodiscard]] bool wants_redraw() const noexcept {
        if (!redraw_pending()) return false;
        const auto now = Clock::now();
        return now >= s_->retry_at && s_->may_ask(now);
    }
    [[nodiscard]] std::chrono::nanoseconds redraw_poll() const noexcept { return kRetry; }
    /// Two frames are on the GPU: another would only queue behind them. (One
    /// may: a frame and its pixels each take most of a refresh on a phone, and
    /// done one after the other, not side by side, they make every second one.)
    [[nodiscard]] bool frame_queue_full() const noexcept { return s_ && s_->attached && s_->gpu->busy(2); }
    [[nodiscard]] std::uint64_t frames_skipped() const noexcept { return s_ ? s_->skipped : 0; }
    [[nodiscard]] std::uint64_t frames_presented() const noexcept { return s_ ? s_->frames : 0; }
    [[nodiscard]] std::optional<DisplayTiming> display_timing() const noexcept { return ios::port().timing(); }
    /// How long before a refresh a frame must be handed over to be on it, learned from those shown.
    [[nodiscard]] std::chrono::nanoseconds latch_margin() const noexcept {
        return std::chrono::nanoseconds{static_cast<std::int64_t>((s_ ? s_->latch.margin(ios::port().period_s()) : 0.0) * 1e9)};
    }
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> latch_misses() const noexcept { return s_ ? s_->latch.misses() : std::pair<std::uint64_t, std::uint64_t>{}; }

    [[nodiscard]] double now() const noexcept { return ios::seconds(); }
    [[nodiscard]] double double_click_interval() const noexcept { return TouchGestures::kAgain; }
    [[nodiscard]] bool listened_to() const noexcept { return s_ && s_->layer != nullptr && ios::port().listened.load(std::memory_order_relaxed); }
    void speak(std::vector<a11y::Spoken> all) { if (const auto& f = ios::port().services.speak; f && s_) f(std::move(all), s_->dpi); }
    /// What glides has nowhere left to go.
    void end_glide() noexcept { if (s_) s_->touch.rest(); }
    void set_title(std::string_view) {}
    void set_cursor(CursorShape) {}
    void set_clipboard(std::string_view t) {
        if (const auto& f = ios::port().services.set_clipboard) f(std::string{t});
    }
    [[nodiscard]] std::string get_clipboard() {
        const auto& f = ios::port().services.get_clipboard;
        return f ? f() : std::string{};
    }
    void set_text_input(bool on, Rect caret) {
        if (!s_) return;
        const Rect px{caret.origin.x * s_->dpi, caret.origin.y * s_->dpi, caret.size.x * s_->dpi, caret.size.y * s_->dpi};
        if (const auto& f = ios::port().services.text_input) f(on, px);
    }

    /// (a presented drawable cannot be read back: shots are the simulator's)
    [[nodiscard]] std::vector<std::uint8_t> read_pixels() { return {}; }

    [[nodiscard]] static constexpr bool lcd_text() noexcept { return false; }
    void set_coverage_sampler(const backend::CoverageSampler* c) { if (s_) s_->images.set_glyphs(c); }
    template <typename AtlasT>
    void set_atlas_source(AtlasT* atlas) {
        if (!s_) return;
        if (atlas == nullptr) { s_->atlas_sync = nullptr; return; }
        s_->atlas_sync = [atlas](backend::MetalDevice& d) { d.sync_atlas(*atlas); };
    }
    void upload_image(std::uint32_t id, std::shared_ptr<const ImageData> img) {
        const backend::mtl::AutoreleasePool pool;
        if (s_) images::upload(s_->images, s_->attached ? s_->gpu.get() : nullptr, id, std::move(img));
    }
    void release_image(std::uint32_t id) {
        const backend::mtl::AutoreleasePool pool;
        if (s_) images::release(s_->images, s_->attached ? s_->gpu.get() : nullptr, id);
    }
    [[nodiscard]] Vec2 pixel_size() const noexcept { return Vec2{size().x * dpi_scale(), size().y * dpi_scale()}; }
    [[nodiscard]] static constexpr std::string_view renderer_name() noexcept { return "metal"; }
    [[nodiscard]] bool gpu_active() const noexcept { return s_ && s_->attached; }

  private:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kRetry{16};

    IosWindow() = default;

    struct State {
        bool  open = true, transparent = false;
        bool  told = false;       ///< the program has heard its size
        Vec2  size{};
        float dpi = 1.0f;
        int   px_w = 0, px_h = 0;
        ios::Port::Px safe{};
        id    layer = nullptr;    ///< a reference of ours; null while out of sight
        id    drawn_on = nullptr; ///< the layer `gpu` is attached to (a reference too)
        std::uint64_t generation = 0;

        std::unique_ptr<backend::MetalDevice> gpu;
        bool attached = false, replayed = false;
        std::function<void(backend::MetalDevice&)> atlas_sync;
        backend::ImageStore images;
        DrawList      last;
        Color<Srgb>   last_clear{};
        bool          had_frame = false;
        Clock::time_point retry_at{};   ///< a frame is owed, and when to try again
        std::uint64_t frames = 0, skipped = 0;
        LatchLearner latch;

        std::vector<ios::Port::In> in;
        TouchGestures touch;

        State() = default;
        State(const State&) = delete;
        State& operator=(const State&) = delete;
        ~State() {
            gpu.reset();
            ios::Port::drop(layer);
            ios::Port::drop(drawn_on);
        }

        /// The layer and size the app has now. True: a new size.
        bool adopt(const ios::Port::Now& now) {
            if (now.generation != generation) {
                if (now.layer == nullptr) finish();
                ios::Port::drop(std::exchange(layer, now.layer));
                generation = now.generation;
                if (layer != nullptr && attached) {
                    if (layer == drawn_on) gpu->forget_screen();   // (back from the background: drawn whole)
                    else lose();
                }
                had_frame = false;
                retry_at = layer != nullptr ? Clock::now() : Clock::time_point{};
                ios::port().settled(generation);
            } else {
                ios::Port::drop(now.layer);
            }
            const bool moved = std::exchange(safe, now.safe) != now.safe;
            if (now.px_w <= 0 || now.px_h <= 0 || (now.px_w == px_w && now.px_h == px_h && now.dpi == dpi)) return moved;
            px_w = now.px_w;
            px_h = now.px_h;
            dpi = now.dpi;
            size = Vec2{static_cast<float>(px_w) / dpi, static_cast<float>(px_h) / dpi};
            if (attached) gpu->resize(size, dpi);
            return true;
        }

        [[nodiscard]] SafeArea safe_area() const noexcept {
            const auto px = [this](int n) { return static_cast<float>(n) / dpi; };
            return SafeArea{Insets{px(safe.top), px(safe.right), px(safe.bottom), px(safe.left)}, px(safe.keyboard)};
        }

        /// The refresh a frame handed over now is for, on Metal's clock; none
        /// while the display link rested, when that is a guess.
        [[nodiscard]] static backend::FrameTag aim() noexcept {
            const auto t = ios::port().timing();
            if (!t || t->period.count() <= 0) return {};
            const double period = std::chrono::duration<double>(t->period).count();
            const double since = std::chrono::duration<double>(Clock::now() - t->vblank).count();
            if (since > 8.0 * period) return {};
            const double left = (std::floor(since / period) + 1.0) * period - since;
            return {.commit_s = backend::host_seconds(), .target_s = backend::host_seconds() + left};
        }
        void learn() {
            for (const auto& f : gpu->take_presented())
                if (f.presented_s > 0.0 && f.tag.target_s > 0.0) latch.frame(f.tag.target_s, f.submit_s, f.presented_s, ios::port().period_s());
        }

        /// Asked for a drawable while the display holds them all, Metal blocks for a second.
        [[nodiscard]] bool may_ask(Clock::time_point now) const { return !attached || gpu->drawable_returned() || now >= retry_at + std::chrono::seconds{1}; }

        bool attach() {
            if (attached) return true;
            if (Clock::now() < retry_at) return false;
            gpu = std::make_unique<backend::MetalDevice>();
            gpu->set_transparent(transparent);
            if (!gpu->attach_layer(layer, dpi)) {
                ::mayag::diag::say("mayag: no Metal on this layer\n");
                gpu.reset();
                retry_at = Clock::now() + std::chrono::seconds{1};
                return false;
            }
            gpu->resize(size, dpi);
            ios::Port::drop(std::exchange(drawn_on, ios::Port::keep(layer)));
            attached = true;
            if (!std::exchange(replayed, true)) images::replay(images, *gpu);
            return true;
        }
        void lose() {
            gpu.reset();
            attached = replayed = had_frame = false;
        }
        /// What was handed to the GPU is done before iOS hears that we are.
        void finish() const { if (attached) gpu->finish(); }
    };

    std::unique_ptr<State> s_;
};

static_assert(check_capabilities<IosWindow, caps<cap::event_fd, cap::counts_skipped_frames, cap::reports_queue_full, cap::latches_late,
                                                 cap::counts_latch_misses, cap::reports_display_timing,
                                                 cap::asks_for_redraw, cap::owes_redraw, cap::times_redraw, cap::knows_sight, cap::speaks,
                                                 cap::uploads_images, cap::takes_text_input>>());

}  // namespace mayag::platform

#endif  // MAYAG_WINDOW_UIKIT
