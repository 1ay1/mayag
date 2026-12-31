#pragma once
// mayag::platform::phone -- what a window is on every phone.
//
// Two threads. The system's own (Android's UI thread, UIKit's main one) gives
// what it says to the Port: a surface came, changed or goes, a touch, a key,
// text. The program runs on a thread of its own, which owns the window, sleeps
// in jaal's reactor on one descriptor and draws. Nothing the program does can
// make the system's thread miss its deadline, and no keyboard animation holds
// up a frame.
//
// android_window.hpp and ios_window.hpp add what only one of them has: how a
// surface is held, what wakes the program, when the display refreshes, and the
// GPU. The rest is here, once.

#include "../backend/software.hpp"
#include "../core/a11y_types.hpp"
#include "../core/event.hpp"
#include "../render/draw_list.hpp"
#include "images.hpp"
#include "touch.hpp"
#include "types.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace mayag::platform::phone {

[[nodiscard]] inline double seconds() noexcept {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// What the program asks of the app around it. Called on the program's thread;
/// set before the program is started.
struct Services {
    std::function<void(std::string)> set_clipboard;
    std::function<std::string()>     get_clipboard;
    std::function<void(bool, Rect)>  text_input;   ///< something takes text, and where its caret is (px)
    std::function<void()>            held;         ///< a hold began: a tick under the finger
    std::function<void(std::vector<a11y::Spoken>, float)> speak;   ///< what is on the screen now, and px per logical px
    std::function<void()>            frames;       ///< refreshes are wanted again (iOS: Port::refreshed)
};

/// When the display refreshes: told by the thread that hears it, read by the program's.
class Refresh {
  public:
    /// One began at `at`, ns on steady_clock.
    void began(std::int64_t at) noexcept {
        at_.store(at, std::memory_order_relaxed);
        seq_.fetch_add(1, std::memory_order_release);
    }
    /// How long one lasts, ns.
    void lasts(std::int64_t period) noexcept { if (period > 0) period_.store(period, std::memory_order_relaxed); }

    [[nodiscard]] std::optional<DisplayTiming> timing() const noexcept {
        const auto seq = seq_.load(std::memory_order_acquire);
        if (seq == 0) return std::nullopt;
        return DisplayTiming{std::chrono::steady_clock::time_point{std::chrono::nanoseconds{at_.load(std::memory_order_relaxed)}},
                             std::chrono::nanoseconds{period_.load(std::memory_order_relaxed)}, seq};
    }
    [[nodiscard]] double period_s() const noexcept { return static_cast<double>(period_.load(std::memory_order_relaxed)) * 1e-9; }

  private:
    std::atomic<std::int64_t>  at_{0}, period_{16'666'667};
    std::atomic<std::uint64_t> seq_{0};
};

/// Between the two threads. `Native` is one system's: its `Surface` (a pointer),
/// keep() and drop() (a reference to one, null is nothing), and wake().
template <class Native>
class Port : public Native {
  public:
    using Surface = typename Native::Surface;

    Services services;
    std::atomic<bool> listened{false};   ///< a screen reader is on

    Port() = default;
    Port(const Port&) = delete;
    Port& operator=(const Port&) = delete;

    // ── the system's thread ────────────────────────────────────────────

    /// A surface to draw on, or its new size. The port keeps its own reference.
    void surface(Surface to, int px_w, int px_h, float dpi) {
        {
            std::lock_guard lk{mu_};
            if (to != surface_) {
                Native::keep(to);
                Native::drop(std::exchange(surface_, to));
                ++generation_;
            }
            px_w_ = px_w;
            px_h_ = px_h;
            dpi_ = dpi;
        }
        came_.notify_all();
        this->wake();
    }
    /// What the system draws over it, px (`keyboard`: from the bottom).
    void safe_area(int left, int top, int right, int bottom, int keyboard) {
        {
            std::lock_guard lk{mu_};
            const Px now{left, top, right, bottom, keyboard};
            if (now == safe_) return;
            safe_ = now;
        }
        this->wake();
    }
    /// The system takes it back: returns once nothing draws on it any more.
    void surface_gone() {
        std::unique_lock lk{mu_};
        if (surface_ == nullptr) return;
        Native::drop(std::exchange(surface_, nullptr));
        const auto mine = ++generation_;
        this->wake();
        if (!held_) return;   // the program has not come as far as to take one: it answers nobody yet
        // (bounded: the window drawing holds a reference of its own, so a late
        // frame draws on an abandoned surface, which is an error and no crash)
        came_.wait_for(lk, std::chrono::seconds{1}, [&] { return settled_ >= mine || closed_; });
    }
    void push(Event e) {
        { std::lock_guard lk{mu_}; events_.push_back(In{std::move(e)}); }
        this->wake();
    }
    void touch(const TouchInput& t) {
        { std::lock_guard lk{mu_}; events_.push_back(In{t}); }
        this->wake();
    }
    void close() {
        { std::lock_guard lk{mu_}; closed_ = true; }
        came_.notify_all();
        this->wake();
    }

    // ── the program's ──────────────────────────────────────────────────

    using In = std::variant<Event, TouchInput>;
    struct Px { int left = 0, top = 0, right = 0, bottom = 0, keyboard = 0; friend bool operator==(const Px&, const Px&) = default; };
    struct Now {
        Surface       surface = nullptr;   ///< with a reference for the taker
        std::uint64_t generation = 0;
        int           px_w = 0, px_h = 0;
        float         dpi = 1.0f;
        bool          closed = false;
        Px            safe{};
    };
    /// Waits for the first one that has a size.
    [[nodiscard]] Now wait_surface() {
        std::unique_lock lk{mu_};
        came_.wait(lk, [&] { return (surface_ != nullptr && px_w_ > 0 && px_h_ > 0) || closed_; });
        return now_locked();
    }
    [[nodiscard]] Now take(std::vector<In>& in) {
        std::lock_guard lk{mu_};
        in.swap(events_);
        return now_locked();
    }
    void settled(std::uint64_t generation) {
        { std::lock_guard lk{mu_}; settled_ = generation; held_ = given_; }
        came_.notify_all();
    }

  private:
    [[nodiscard]] Now now_locked() {
        Native::keep(surface_);
        given_ = surface_ != nullptr;
        held_ = held_ || given_;
        return Now{surface_, generation_, px_w_, px_h_, dpi_, closed_, safe_};
    }

    std::mutex mu_;
    std::condition_variable came_;
    std::vector<In> events_;
    Surface        surface_ = nullptr;
    std::uint64_t  generation_ = 0, settled_ = 0;
    int            px_w_ = 0, px_h_ = 0;
    float          dpi_ = 1.0f;
    bool           closed_ = false;
    bool           given_ = false, held_ = false;   ///< the last take had a surface; the program may be drawing on one
    Px             safe_{};
};

/// What a window of either phone keeps. The one that is made of it adds:
///   port()          the app's one (static)
///   Pool            what an image's upload is done within
///   adopt(now)      takes the surface and size there are now; true: a new size (resize() is its end)
///   woken()         the descriptor was readable
///   book()          has it readable again when the fingers down have something coming
template <class PortT, class DeviceT>
struct State {
    using Port = PortT;
    using Device = DeviceT;

    bool  open = true, transparent = false;
    bool  told = false;       ///< the program has heard its size
    Vec2  size{};
    float dpi = 1.0f;
    int   px_w = 0, px_h = 0;
    typename Port::Px safe{};
    typename Port::Surface surface = nullptr;   ///< a reference of ours; null while out of sight
    std::uint64_t generation = 0;

    std::unique_ptr<Device> gpu;
    bool attached = false;    ///< it draws on `surface`
    bool replayed = false;    ///< it has the images uploaded before it was there
    std::function<void(Device&)> atlas_sync;
    backend::ImageStore images;
    DrawList      last;
    Color<Srgb>   last_clear{};
    bool          had_frame = false;
    std::uint64_t frames = 0, skipped = 0;

    std::vector<typename Port::In> in;
    TouchGestures touch;

    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;

    /// True: another size, or something else of the system's over it.
    bool resize(const typename Port::Now& now) {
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
    /// The GPU draws on `surface`: it has what was uploaded before.
    void attach_done() {
        attached = true;
        if (!std::exchange(replayed, true)) images::replay(images, *gpu);
    }
    void lose() {
        gpu.reset();
        attached = replayed = had_frame = false;
    }
};

/// What a window of either phone answers, out of its State.
template <class S>
class Window {
  public:
    void close() { if (s_) s_->open = false; }
    [[nodiscard]] bool  is_open() const noexcept { return s_ && s_->open; }
    [[nodiscard]] Vec2  size() const noexcept { return s_ ? s_->size : Vec2{}; }
    [[nodiscard]] float dpi_scale() const noexcept { return s_ ? s_->dpi : 1.0f; }
    [[nodiscard]] Vec2  pixel_size() const noexcept { return Vec2{size().x * dpi_scale(), size().y * dpi_scale()}; }

    [[nodiscard]] std::vector<Event> dispatch() {
        std::vector<Event> out;
        if (!s_) return out;
        S& s = *s_;
        s.woken();
        s.in.clear();
        const auto now = S::port().take(s.in);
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
        s.touch.tick(seconds(), out);
        if (s.touch.take_held() && S::port().services.held) S::port().services.held();
        s.book();
        return out;
    }

    /// Nobody sees it: the app is in the background, or the screen is off.
    [[nodiscard]] bool out_of_sight() const noexcept { return !s_ || s_->surface == nullptr; }
    [[nodiscard]] std::uint64_t frames_skipped() const noexcept { return s_ ? s_->skipped : 0; }
    [[nodiscard]] std::uint64_t frames_presented() const noexcept { return s_ ? s_->frames : 0; }
    [[nodiscard]] bool gpu_active() const noexcept { return s_ && s_->attached; }

    [[nodiscard]] double now() const noexcept { return seconds(); }
    [[nodiscard]] double double_click_interval() const noexcept { return TouchGestures::kAgain; }
    /// What glides has nowhere left to go.
    void end_glide() noexcept { if (s_) s_->touch.rest(); }
    [[nodiscard]] bool listened_to() const noexcept { return !out_of_sight() && S::port().listened.load(std::memory_order_relaxed); }
    void speak(std::vector<a11y::Spoken> all) { if (const auto& f = S::port().services.speak; f && s_) f(std::move(all), s_->dpi); }
    void set_title(std::string_view) {}
    void set_cursor(CursorShape) {}
    void set_clipboard(std::string_view t) {
        if (const auto& f = S::port().services.set_clipboard) f(std::string{t});
    }
    [[nodiscard]] std::string get_clipboard() {
        const auto& f = S::port().services.get_clipboard;
        return f ? f() : std::string{};
    }
    void set_text_input(bool on, Rect caret) {
        if (!s_) return;
        const Rect px{caret.origin.x * s_->dpi, caret.origin.y * s_->dpi, caret.size.x * s_->dpi, caret.size.y * s_->dpi};
        if (const auto& f = S::port().services.text_input) f(on, px);
    }

    /// Phones' subpixels are no stripes, and they turn.
    [[nodiscard]] static constexpr bool lcd_text() noexcept { return false; }
    void set_coverage_sampler(const backend::CoverageSampler* c) { if (s_) s_->images.set_glyphs(c); }
    template <typename AtlasT>
    void set_atlas_source(AtlasT* atlas) {
        if (!s_) return;
        if (atlas == nullptr) { s_->atlas_sync = nullptr; return; }
        s_->atlas_sync = [atlas](typename S::Device& d) { d.sync_atlas(*atlas); };
    }
    void upload_image(std::uint32_t id, std::shared_ptr<const ImageData> img) {
        [[maybe_unused]] const typename S::Pool pool{};
        if (s_) images::upload(s_->images, s_->attached ? s_->gpu.get() : nullptr, id, std::move(img));
    }
    void release_image(std::uint32_t id) {
        [[maybe_unused]] const typename S::Pool pool{};
        if (s_) images::release(s_->images, s_->attached ? s_->gpu.get() : nullptr, id);
    }

  protected:
    Window() = default;
    std::unique_ptr<S> s_;
};

}  // namespace mayag::platform::phone
