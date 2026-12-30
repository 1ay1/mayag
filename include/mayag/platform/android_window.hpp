#pragma once
// mayag::platform::AndroidWindow -- an Activity's surface, drawn with Vulkan.
//
// Two threads. The Activity's own (Java's UI thread) gives what Android says to
// android::Port: a surface came, changed or goes, a touch, a key, text. The
// program runs on a thread of its own, which owns this window, sleeps in jaal's
// reactor on one descriptor and draws. Nothing the program does can make the
// Activity miss its deadline, and no keyboard animation holds up a frame.
//
// Android takes the surface away whenever the app leaves the screen. The GPU
// device, its pipelines, the glyph atlas and the images stay: coming back costs
// a swapchain.

#include "../core/target.hpp"
#if MAYAG_WINDOW_ANDROID

#include "../backend/software.hpp"
#include "../backend/vulkan.hpp"
#include "../core/diag.hpp"
#include "../core/event.hpp"
#include "../render/draw_list.hpp"
#include "concepts.hpp"
#include "images.hpp"
#include "touch.hpp"
#include "types.hpp"

#include <android/choreographer.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mayag::platform {

namespace android {

[[nodiscard]] inline double seconds() noexcept {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// What the program asks of the Activity. Called on the program's thread; the
/// app's Java side sets them before it starts the program.
struct Services {
    std::function<void(std::string)> set_clipboard;
    std::function<std::string()>     get_clipboard;
    std::function<void(bool, Rect)>  text_input;   ///< something takes text, and where its caret is (px)
    std::function<void()>            held;         ///< a hold began: a tick under the finger
    std::function<void(std::vector<a11y::Spoken>, float)> speak;   ///< what is on the screen now, and px per logical px
};

/// Between the two threads.
class Port {
  public:
    Services services;
    std::atomic<bool> listened{false};   ///< a screen reader is on

    Port() : wake_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
    Port(const Port&) = delete;
    Port& operator=(const Port&) = delete;

    // ── the Activity's thread ──────────────────────────────────────────

    /// A surface, or its new size. The port keeps its own reference.
    void surface(ANativeWindow* w, int px_w, int px_h, float dpi) {
        {
            std::lock_guard lk{mu_};
            if (w != window_) {
                if (window_ != nullptr) ::ANativeWindow_release(window_);
                window_ = w;
                if (window_ != nullptr) ::ANativeWindow_acquire(window_);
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
    /// Android takes it back: returns once nothing draws on it any more.
    void surface_gone() {
        std::unique_lock lk{mu_};
        if (window_ == nullptr) return;
        ::ANativeWindow_release(window_);
        window_ = nullptr;
        const auto mine = ++generation_;
        wake();
        // (bounded: the window drawing holds a reference of its own, so a late
        // frame draws on an abandoned surface, which is an error and no crash)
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
        const std::uint64_t one = 1;
        (void)!::write(wake_, &one, sizeof one);
    }

    // ── the program's ──────────────────────────────────────────────────

    using In = std::variant<Event, TouchInput>;
    struct Px { int left = 0, top = 0, right = 0, bottom = 0, keyboard = 0; friend bool operator==(const Px&, const Px&) = default; };
    struct Now {
        ANativeWindow* window = nullptr;   ///< with a reference for the taker
        std::uint64_t  generation = 0;
        int            px_w = 0, px_h = 0;
        float          dpi = 1.0f;
        bool           closed = false;
        Px             safe{};
    };
    [[nodiscard]] Now wait_surface() {
        std::unique_lock lk{mu_};
        came_.wait(lk, [&] { return (window_ != nullptr && px_w_ > 0 && px_h_ > 0) || closed_; });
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
    [[nodiscard]] int handle() const noexcept { return wake_; }

  private:
    [[nodiscard]] Now now_locked() {
        if (window_ != nullptr) ::ANativeWindow_acquire(window_);
        return Now{window_, generation_, px_w_, px_h_, dpi_, closed_, safe_};
    }

    std::mutex mu_;
    std::condition_variable came_;
    std::vector<In> events_;
    ANativeWindow* window_ = nullptr;
    std::uint64_t  generation_ = 0, settled_ = 0;
    int            px_w_ = 0, px_h_ = 0;
    float          dpi_ = 1.0f;
    bool           closed_ = false;
    Px             safe_{};
    int            wake_ = -1;
};

/// The app's one port: the process has one Activity.
[[nodiscard]] inline Port& port() {
    static Port p;
    return p;
}

/// When the display refreshes: Android tells it to a thread with a looper, so
/// one waits for it here. Asked for once a frame, asleep otherwise.
class Vsync {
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
    [[nodiscard]] std::optional<DisplayTiming> timing() const noexcept {
        const auto seq = seq_.load(std::memory_order_acquire);
        if (seq == 0) return std::nullopt;
        return DisplayTiming{std::chrono::steady_clock::time_point{std::chrono::nanoseconds{at_.load(std::memory_order_relaxed)}},
                             std::chrono::nanoseconds{period_.load(std::memory_order_relaxed)}, seq};
    }
    [[nodiscard]] double period_s() const noexcept { return static_cast<double>(period_.load(std::memory_order_relaxed)) * 1e-9; }

  private:
    void run() {
        ALooper* l = ::ALooper_prepare(0);
        ::ALooper_acquire(l);
        AChoreographer* c = ::AChoreographer_getInstance();
        ::AChoreographer_registerRefreshRateCallback(c, [](std::int64_t ns, void* me) {
            if (ns > 0) static_cast<Vsync*>(me)->period_.store(ns, std::memory_order_relaxed);
        }, this);
        looper_.store(l);
        while (!stop_.load()) {
            if (asked_.load() && !posted_) {
                posted_ = true;
                ::AChoreographer_postFrameCallback64(c, [](std::int64_t ns, void* me) {
                    auto& v = *static_cast<Vsync*>(me);
                    v.posted_ = false;
                    v.asked_.store(false);
                    v.at_.store(ns, std::memory_order_relaxed);
                    v.seq_.fetch_add(1, std::memory_order_release);
                }, this);
            }
            (void)::ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
        }
    }
    std::atomic<ALooper*>      looper_{nullptr};
    std::atomic<bool>          stop_{false}, asked_{true};
    std::atomic<std::int64_t>  at_{0}, period_{16'666'667};
    std::atomic<std::uint64_t> seq_{0};
    bool                       posted_ = false;   // its thread's alone
    std::thread                thread_;
};

}  // namespace android

class AndroidWindow {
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
        if (now.closed) return std::nullopt;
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

    void close() { if (s_) s_->open = false; }
    [[nodiscard]] bool  is_open() const noexcept { return s_ && s_->open; }
    [[nodiscard]] Vec2  size() const noexcept { return s_ ? s_->size : Vec2{}; }
    [[nodiscard]] float dpi_scale() const noexcept { return s_ ? s_->dpi : 1.0f; }
    /// The port's wake and the gestures' timer, as one descriptor.
    [[nodiscard]] int   fd() const noexcept { return s_ ? s_->poll : -1; }

    [[nodiscard]] std::vector<Event> dispatch() {
        std::vector<Event> out;
        if (!s_) return out;
        State& s = *s_;
        std::uint64_t n = 0;
        (void)!::read(android::port().handle(), &n, sizeof n);
        (void)!::read(s.timer, &n, sizeof n);
        s.in.clear();
        const auto now = android::port().take(s.in);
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
        s.touch.tick(android::seconds(), out);
        if (s.touch.take_held() && android::port().services.held) android::port().services.held();
        s.book();
        return out;
    }

    void present(const DrawList& dl, Color<Srgb> clear) {
        if (!s_ || s_->window == nullptr) return;
        State& s = *s_;
        for (int tries = 0; tries < 2; ++tries) {
            if (!s.attach()) return;
            if (s.atlas_sync) s.atlas_sync(*s.gpu);
            if (s.had_frame && clear == s.last_clear && dl.same_as(s.last) && !s.gpu->needs_present()) {
                ++s.skipped;
                return;
            }
            s.vsync.ask();
            if (s.gpu->submit(dl, clear)) {
                s.last.assign_from(dl);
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

    /// Nobody sees it: the app is in the background, or the screen is off.
    [[nodiscard]] bool out_of_sight() const noexcept { return !s_ || s_->window == nullptr; }
    [[nodiscard]] bool wants_redraw() const noexcept { return s_ && s_->window != nullptr && s_->owed; }
    [[nodiscard]] std::uint64_t frames_skipped() const noexcept { return s_ ? s_->skipped : 0; }
    [[nodiscard]] std::uint64_t frames_presented() const noexcept { return s_ ? s_->frames : 0; }
    [[nodiscard]] bool replaces_queued_frames() const noexcept { return s_ && s_->attached && s_->gpu->replaces_queued(); }
    [[nodiscard]] std::optional<DisplayTiming> display_timing() const noexcept { return s_ ? s_->vsync.timing() : std::nullopt; }

    [[nodiscard]] double now() const noexcept { return android::seconds(); }
    [[nodiscard]] double double_click_interval() const noexcept { return TouchGestures::kAgain; }
    [[nodiscard]] bool listened_to() const noexcept { return s_ && s_->window != nullptr && android::port().listened.load(std::memory_order_relaxed); }
    void speak(std::vector<a11y::Spoken> all) { if (const auto& f = android::port().services.speak; f && s_) f(std::move(all), s_->dpi); }
    /// What glides has nowhere left to go.
    void end_glide() noexcept { if (s_) s_->touch.rest(); }
    void set_title(std::string_view) {}
    void set_cursor(CursorShape) {}
    void set_clipboard(std::string_view t) {
        if (const auto& f = android::port().services.set_clipboard) f(std::string{t});
    }
    [[nodiscard]] std::string get_clipboard() {
        const auto& f = android::port().services.get_clipboard;
        return f ? f() : std::string{};
    }
    void set_text_input(bool on, Rect caret) {
        if (!s_) return;
        const Rect px{caret.origin.x * s_->dpi, caret.origin.y * s_->dpi, caret.size.x * s_->dpi, caret.size.y * s_->dpi};
        if (const auto& f = android::port().services.text_input) f(on, px);
    }

    [[nodiscard]] std::vector<std::uint8_t> read_pixels() {
        std::vector<std::uint8_t> px;
        if (s_ && s_->attached) (void)s_->gpu->read_swapchain(px);
        return px;
    }

    /// Phones' subpixels are no stripes, and they turn.
    [[nodiscard]] static constexpr bool lcd_text() noexcept { return false; }
    void set_coverage_sampler(const backend::CoverageSampler* c) { if (s_) s_->images.set_glyphs(c); }
    template <typename AtlasT>
    void set_atlas_source(AtlasT* atlas) {
        if (!s_) return;
        if (atlas == nullptr) { s_->atlas_sync = nullptr; return; }
        s_->atlas_sync = [atlas](backend::VulkanDevice& d) { d.sync_atlas(*atlas); };
    }
    void upload_image(std::uint32_t id, std::shared_ptr<const ImageData> img) {
        if (s_) images::upload(s_->images, s_->attached ? s_->gpu.get() : nullptr, id, std::move(img));
    }
    void release_image(std::uint32_t id) {
        if (s_) images::release(s_->images, s_->attached ? s_->gpu.get() : nullptr, id);
    }
    [[nodiscard]] Vec2 pixel_size() const noexcept { return Vec2{size().x * dpi_scale(), size().y * dpi_scale()}; }
    [[nodiscard]] const char* device_name() const noexcept { return s_ && s_->attached ? s_->gpu->device_name() : nullptr; }
    [[nodiscard]] static constexpr std::string_view renderer_name() noexcept { return "vulkan"; }
    [[nodiscard]] bool gpu_active() const noexcept { return s_ && s_->attached; }

  private:
    AndroidWindow() = default;

    struct State {
        bool  open = true, transparent = false;
        bool  told = false;       ///< the program has heard its size
        Vec2  size{};
        float dpi = 1.0f;
        int   px_w = 0, px_h = 0;
        android::Port::Px safe{};
        int   poll = -1, timer = -1;
        ANativeWindow* window = nullptr;   ///< a reference of ours
        std::uint64_t  generation = 0;

        std::unique_ptr<backend::VulkanDevice> gpu;
        bool attached = false;    ///< it draws on `window`
        bool replayed = false;    ///< it has the images uploaded before it was there
        std::function<void(backend::VulkanDevice&)> atlas_sync;
        backend::ImageStore images;
        DrawList      last;
        Color<Srgb>   last_clear{};
        bool          had_frame = false, owed = false;
        std::uint64_t frames = 0, skipped = 0;

        std::vector<android::Port::In> in;
        TouchGestures  touch;
        android::Vsync vsync;

        State() = default;
        State(const State&) = delete;
        State& operator=(const State&) = delete;
        ~State() {
            gpu.reset();
            if (window != nullptr) ::ANativeWindow_release(window);
            if (poll >= 0) ::close(poll);
            if (timer >= 0) ::close(timer);
        }

        /// The surface and size the Activity has now. True: a new size.
        bool adopt(const android::Port::Now& now) {
            if (now.generation != generation) {
                if (attached) gpu->detach_surface();
                attached = had_frame = false;
                if (window != nullptr) ::ANativeWindow_release(window);
                window = now.window;
                generation = now.generation;
                owed = window != nullptr;
                android::port().settled(generation);
            } else if (now.window != nullptr) {
                ::ANativeWindow_release(now.window);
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

        bool attach() {
            if (attached) return true;
            if (!gpu) gpu = std::make_unique<backend::VulkanDevice>();
            gpu->set_transparent(transparent);
            if (!gpu->attach_android(window, size, dpi)) {
                ::mayag::diag::say("mayag: no Vulkan on this surface\n");
                lose();
                return false;
            }
            attached = true;
            if (!std::exchange(replayed, true)) images::replay(images, *gpu);
            return true;
        }
        void lose() {
            gpu.reset();
            attached = replayed = had_frame = false;
            owed = window != nullptr;
        }

        /// The timer, for what the fingers down have coming.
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

    std::unique_ptr<State> s_;
};

static_assert(check_capabilities<AndroidWindow, caps<cap::event_fd, cap::replaces_queued_frames, cap::counts_skipped_frames,
                                                     cap::reports_display_timing, cap::asks_for_redraw, cap::knows_sight, cap::speaks,
                                                     cap::uploads_images, cap::takes_text_input>>());

}  // namespace mayag::platform

#endif  // MAYAG_WINDOW_ANDROID
