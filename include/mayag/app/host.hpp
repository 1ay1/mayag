#pragma once
// mayag/app/host.hpp — window_host: mayag as a jaal host.
//
// jaal runs the program: model, update, Cmd, Sub, timers, tasks, streams,
// faults, and the waiting. mayag draws it. This is the class where they meet,
// the GUI twin of maya's terminal_host.
//
// The host protocol (jaal/kernel/run.hpp), each step one window call:
//
//   attach(cx)       watch the window's fd (the Wayland display) with jaal's
//                    reactor. A window with no fd (headless) skips this.
//   on_ready(cx, r)  window.dispatch() -> raw events; turn pointer input into
//                    gestures against the laid-out tree; emit each one, and
//                    jaal hands it to the program's on(model, event).
//   present(k)       view(model, ctx) -> layout -> paint -> window.present().
//   owes_frame()     a frame is due: on_frame is subscribed, a spring is
//   wait_hint()      still moving, or hover changed. jaal wakes for those and
//                    sleeps otherwise, so an idle app costs nothing.
//   start/stop_source(on_frame)   the frame clock, while subscribe() asks.
//   handle(effect)   window effects: title, clipboard, images, focus, ...
//
// The host holds presentation state only (the laid-out tree, hover/press/
// focus, overlays, tracked springs). The model lives in the jaal kernel.

#include "../backend/software.hpp"
#include "../core/motion.hpp"
#include "../core/startup.hpp"
#include "../dsl/dsl.hpp"
#include "../font/font.hpp"
#include "../font/system.hpp"
#include "../layout/audit.hpp"
#include "../layout/flex.hpp"
#include "../render/draw_list.hpp"
#include "../render/painter.hpp"
#include "../scene/a11y.hpp"
#include "../scene/memo.hpp"
#include "../scene/node.hpp"
#include "../scene/overlay.hpp"
#include "context.hpp"
#include "../scene/cascade.hpp"
#include "../style/theme.hpp"
#include "effects.hpp"
#include "../core/event.hpp"
#include "../platform/concepts.hpp"   // the window capabilities the host asks by name
#include "../platform/thread_clock.hpp"
#include "handlers.hpp"
#include "interaction.hpp"
#include "latency.hpp"
#include "../core/diag.hpp"
#include "pacing.hpp"
#include "sources.hpp"

#include <jaal/jaal.hpp>
#include <jaal/platform/display_clock.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace mayag {

namespace detail {
/// The three font adapters layout and the painter read through. Held by
/// value so the pointers handed out stay valid for the host's lifetime.
struct StackBindings {
    typo::FontStack::DrawLease lease;   ///< this renderer draws through the stack (one at a time)
    typo::StackMeasurer        measurer;
    typo::StackGlyphRenderer   glyphs;
    typo::StackSampler         sampler;
    explicit StackBindings(typo::FontStack& s) : lease{s}, measurer{s}, glyphs{s}, sampler{s} {}
};

/// A tooltip's card: its words, wrapped, and the key chip beside them. As
/// tall as the words are at the width they get -- wrapped into at most
/// `tip_lines` lines, the last with an ellipsis -- in a window `room` big.
inline constexpr int tip_lines = 12;
[[nodiscard]] inline Node tooltip_card(const Theme& t, std::string_view words, std::string_view keys, Vec2 room,
                                       const layout::TextMeasurer& tm) {
    using namespace dsl;
    const float px = t.spaced(9), gap_w = t.spaced(8);
    std::vector<Node> row;
    float left = num::min(380.0f, num::max(room.x - 16.0f, 80.0f)) - 2.0f * px;
    Node chip;
    if (!keys.empty()) {
        chip = (text_owned(std::string{keys}) | font(t.font_size * 0.78f) | monospace
                | fg(var::text_disabled) | pad(1, 5) | border(t.stroke(1), t.border)
                | radius(t.rounded(3))).build();
        left = num::max(left - gap_w - layout::measure(chip, layout::Constraints{room.x, room.y}, tm).x, 60.0f);
    }
    const auto said = [&](float w) {
        return (text_owned(std::string{words}) | font(t.font_size * 0.86f) | fg(var::text_primary)
                | clamp_lines(tip_lines) | line_height(1.3f) | width(w)).build();
    };
    // No wider than its longest line, a pixel to spare -- where that breaks
    // the words as the full width does (at exactly the longest line's width
    // they may break once more). Measured as the cascade leaves them: the
    // theme's face reaches the words only there.
    Node as_drawn = said(left);
    cascade_static(as_drawn, t, room);
    const TextStyle ts = as_drawn.style().text;
    const Vec2 full = tm.measure(words, ts, left);
    float w = num::min(std::ceil(full.x) + 1.0f, left);
    if (tm.measure(words, ts, w).y > full.y) w = left;
    row.push_back(said(w));
    if (!keys.empty()) row.push_back(std::move(chip));
    return (h_list(std::move(row)) | gap(gap_w) | align(Align::center) | pad(t.spaced(5), px)
            | bg(var::overlay) | border(t.stroke(1), t.border_strong) | radius(t.radius_small)
            | shadow(14.0f, colors::black.fade(0.30f), {0.0f, 5.0f}, -3.0f)
            | starting(opacity(0.0f), translate(0.0f, -3.0f)) | transition()
            | role(a11y::Role::text)).build();
}
}  // namespace detail

/// A jaal program mayag can draw: `static Node view(const Model&)`.
template <class P>
concept Program = jaal::Program<P> && jaal::Viewable<P, Node>;

/// view() with `c` as the ambient Ctx.
template <Program P>
[[nodiscard]] Node view_of(const typename P::Model& m, const Ctx& c) {
    detail::ctx_scope scope{c};
    return P::view(m);
}

/// The theme a program renders in for `m`: its `static Theme theme(const
/// Model&)` when it has one, else `fallback` (AppConfig::theme). The live
/// host and one-shot renders both use this, so a screenshot is the app.
template <Program P>
[[nodiscard]] Theme theme_of(const typename P::Model& m, const Theme& fallback) {
    if constexpr (requires { { P::theme(m) } -> std::convertible_to<Theme>; }) return P::theme(m);
    else return fallback;
}

/// view() run to a fixed point, for one-shot renders (screenshots, tests).
///
/// A view reads what LAST frame's layout measured (scrollbar extents live in
/// the model's ScrollState). The live host gets there by drawing one more
/// frame; a single offscreen render has no next frame, so it re-runs view
/// after layout until those measurements stop changing (two passes in
/// practice). The returned tree is resolved against `c.theme` (at rest) and
/// laid out against `size`.
template <Program P>
[[nodiscard]] Node settled_view(const typename P::Model& m, const Ctx& c, Vec2 size,
                                const layout::TextMeasurer& measurer) {
    (void)take_scroll_geometry_changed();
    Node root = view_of<P>(m, c);
    for (int pass = 0; pass < 4; ++pass) {
        cascade_static(root, c.theme, size);
        layout::layout_tree(root, size, measurer);
        if (!take_scroll_geometry_changed()) break;
        if (pass == 3) {
            // still moving after four passes: a view that feeds a scroll
            // measurement back into itself (see window_host's frame loop)
            ::mayag::diag::say("mayag: settled_view: scroll measurements still changing after 4 passes; "
                               "a view sizes something from ScrollState::viewport/content that changes it.\n");
            break;
        }
        root = view_of<P>(m, c);
    }
    return root;
}

// ── configuration ───────────────────────────────────────────────────────

struct AppConfig {
    std::string title = "mayag";
    Vec2        size{1024, 640};
    /// Optional outer-frame origin in physical screen pixels; ignored by platforms without a windowed restore position.
    std::optional<Vec2> screen_position;
    Vec2        min_size{};      ///< the smallest the window resizes to (0: the platform's floor)
    bool        resizable = true;
    bool        vsync     = true;   ///< false: async presents (tearing), input drawn at once: lowest latency
    /// Wayland: show the first frame as soon as there is one, drawn on the CPU
    /// if the GPU's driver is still starting. MAYAG_GPU_WAIT_MS overrides.
    bool        cpu_first = false;
    /// Wayland: open the window at once in the theme's background, before the
    /// first frame is there (WindowConfig::map_early).
    bool        map_early = false;
    /// Ask the compositor for server-side decorations. An app that draws its
    /// own title bar (a terminal, an editor) turns this off; a tiling WM
    /// never decorates either way.
    bool        decorated   = true;
    /// An alpha-capable surface, for apps whose background is translucent.
    bool        transparent = false;
    /// macOS: ⌥ is Alt for the app instead of typing characters (see
    /// platform::WindowConfig::option_as_alt).
    bool        option_as_alt = false;
    /// Wayland: the name of the application's .desktop file, without the
    /// ending (see platform::WindowConfig::app_id).
    std::string app_id = "mayag";
    /// A panel beside the pointer instead of a window (see
    /// platform::WindowConfig::popover).
    bool        popover   = false;
    Theme       theme     = themes::midnight;
    /// Animate theme changes: when `P::theme(model)` changes, the WHOLE UI
    /// morphs from the old theme to the new one -- colours in Oklab, radii,
    /// spacing, type size, depth, springs -- on the theme's own motion
    /// (instant when the new theme's motion_scale is 0: reduced motion).
    bool        theme_morph = true;

    /// The font engine. Null: discovered from the system at startup.
    std::shared_ptr<typo::FontStack> fonts = nullptr;
    /// Or: a function that BUILDS the app's font engine. run() calls it on a
    /// worker while the window opens and the GPU comes up, so an app with
    /// its own font setup (hand: ~100 ms of faces and families) pays for it
    /// in parallel instead of before the window exists. Used when `fonts`
    /// is null. A plain function, so it can cross to the worker.
    std::shared_ptr<typo::FontStack> (*font_loader)() = nullptr;

    bool debug_bounds = false;

    /// Print the active renderer to stderr at startup.
    bool log_renderer = true;

    /// Keep running when update() or view() throws: drop the message (the
    /// model is put back) or keep the last good frame. Off: stop with 70.
    bool catch_exceptions = true;

    /// With catch_exceptions: put the model back as it was before the
    /// message that threw. That takes a copy of the model before EVERY
    /// message -- nothing for a small model, a millisecond or two a key for
    /// one holding a 100k-line file or a 50k-file index. Off: the message is
    /// dropped and the app carries on with the model as update left it.
    bool rollback_on_fault = true;

    /// At most this many ms of rasterising glyphs never drawn before in one
    /// frame, after the first; the rest come in the frames after (0: all at
    /// once). A screen of CJK or emoji takes several frames' time on a phone,
    /// and what moves stands still for it (FontStack::set_raster_budget). A
    /// fast display's frames get less of it (raster_budget_for).
    double raster_budget_ms = 0.0;

    /// Told about every fault (where, what). Empty: one line to stderr.
    std::function<void(std::string_view where, std::string_view what)> on_error = {};

    /// The app animates on purpose, every frame, for as long as it runs (a
    /// visualiser, a screensaver, a game). Silences the busy-loop warning,
    /// which otherwise flags a frame subscription that never stops. An
    /// ordinary UI should leave this off and idle at 0% CPU.
    bool continuous_animation = false;

    /// The whole window by keyboard, for a program whose controls say what a
    /// press does (`| on_click(...)`):
    ///   - Tab stops at those and at text fields, not at every named node;
    ///   - it stays inside the topmost overlay that takes input, or a subtree
    ///     marked `focus_scope`, and passes by one marked `skip_tab`;
    ///   - a control it lands on that is scrolled out of sight is scrolled in;
    ///   - the focused control gets the theme's focus ring, unless it has a
    ///     look of its own for focus.
    /// Off: Tab walks every named node of the main tree, as it always did.
    bool keyboard_navigation = false;
};

// ── the host ────────────────────────────────────────────────────────────

/// One display refresh. The host paces frames itself when nothing better is
/// available (headless, or a compositor that doesn't send frame callbacks).
inline constexpr std::chrono::nanoseconds kFramePeriod{16'666'667};

/// AppConfig::raster_budget_ms on a display with this refresh: never more than
/// three tenths of one, the rest being for what else the frame does (5 ms is
/// a third of a frame at 60 Hz, and most of one at 120).
[[nodiscard]] constexpr double raster_budget_for(double budget_ms, std::chrono::nanoseconds period) noexcept {
    return std::min(budget_ms, 0.3 * std::chrono::duration<double, std::milli>(period).count());
}

/// How long before a vblank the late-latch draw starts. Covers view, layout,
/// paint and the GPU submit (~0.5 ms measured) with room to spare.
inline constexpr std::chrono::nanoseconds kLatchMargin{2'000'000};
/// With a replacing swapchain: frames a refresh before changes wait for the next.
inline constexpr int kFreshPerSlot = 4;

template <Program P, class W, class Clock = jaal::platform::steady_clock>
class window_host {
  public:
    using event_type = window_events;
    /// The runtime's clock, the same one the kernel steps on: real time in an
    /// app, jaal::platform::sim_clock under simulation (set_clock), so a
    /// simulated run paces frames, springs and morphs in simulated time.
    using clock      = Clock;
    using time_point = typename Clock::time_point;
    using duration_t = typename Clock::duration;

    window_host(W& window, AppConfig cfg) : window_(window), cfg_(std::move(cfg)) {
        if (cfg_.fonts == nullptr) cfg_.fonts = typo::system::default_stack();
        bindings_.emplace(*cfg_.fonts);
        window_.set_atlas_source(&cfg_.fonts->atlas());
        window_.set_coverage_sampler(&bindings_->sampler);
        input_.set_multi_click_interval(window_.double_click_interval());
        size_ = window_.size();
        dpi_  = window_.dpi_scale();
        start_ = now_();
        vblank_ = start_;
    }

    window_host(const window_host&)            = delete;
    window_host& operator=(const window_host&) = delete;
    // The lane DROPS queued work when it is destroyed: finish it first, so a
    // save asked for just before the window closed still happens.
    ~window_host() { drain_world(); }

    // ── jaal protocol ───────────────────────────────────────────────────

    template <class Cx>
    void attach(Cx& cx) {
        if constexpr (platform::has<W, platform::cap::event_fd>) {
            // `fd()` is the reactor's handle type, not necessarily an int:
            // an fd on Wayland, a HANDLE on Windows. Compare against the
            // platform's "nothing here" value rather than assuming >= 0.
            using H = typename Cx::reactor::handle;
            const H h = external_loop_ ? H{} : static_cast<H>(window_.fd());
            const bool valid = [&] {
                if constexpr (std::is_pointer_v<H>) return h != nullptr;
                else return h >= 0;
            }();
            if (valid) {
                auto reg = cx.watch(h, jaal::interest::read, kWindow);
                if (!reg) { cx.stop(70); return; }
                reg_.emplace(std::move(*reg));
            }
        }
        // The display's own frame clock, where the OS has one to ask (Windows:
        // DWM's compositor clock). Watched like any handle: one wait() covers
        // input, output, timers and the next frame, and an idle app is never
        // woken -- it ticks only while armed (see pace_clock()). Without one
        // (POSIX, a simulated clock) the host keeps its own pacing.
        if constexpr (std::same_as<time_point, std::chrono::steady_clock::time_point>) {
            if (!external_loop_ && cfg_.vsync) {
                if (auto c = jaal::platform::display_clock::open()) {
                    // The native reactor's type, as clock_reg_ is: a foreign-loop
                    // context (embedded_app) has no `reactor` to ask.
                    using H = jaal::platform::native_reactor::handle;
                    if (auto reg = cx.watch(static_cast<H>(c->handle().get()), jaal::interest::read, kClock)) {
                        dclock_.emplace(std::move(*c));
                        clock_reg_.emplace(std::move(*reg));
                    }
                }
            }
        }
        poll_window_ = !reg_.has_value() && !external_loop_;
        cx_ = [&cx](const window_events& e) { return cx.emit(e); };
        stop_ = [&cx](int code) { cx.stop(code); };
        // A window whose OS can trap the thread in a modal loop (Win32 during
        // a drag-resize or move: DispatchMessage does not return until the
        // mouse is released) gets a way to draw from in there. Without it the
        // content freezes, then snaps, for the whole drag. The callback pumps
        // the window's events into the program and draws immediately, outside
        // the frame pacing: the user is watching this frame land.
        if constexpr (platform::has<W, platform::cap::draws_live>) {
            window_.set_live_draw([this, &cx] {
                if (!cx_ || !live_kernel_) return;
                pump(cx);
                live_kernel_();
            });
        }
        // Anything the window queued while opening (a configure, a resize).
        pump(cx);
    }

    template <class Cx>
    void on_ready(Cx& cx, const jaal::readiness& r) {
        if (r.token == kClock) { take_clock(); return; }
        if (r.token != kWindow) return;
        if (r.hangup || r.error) { cx.stop(0); return; }
        pump(cx);
    }

    /// Read whatever the window has queued and hand it to the program. Also
    /// what a headless driver calls after scripting input.
    template <class Cx>
    void pump(Cx& cx) {
        // The last turn is over: an input it folded without owing a frame got
        // none. Forget it before reading new ones, or the meter times it to
        // some later, unrelated frame. (jaal::run has no end-of-turn hook;
        // embedded_app also calls this from turn().)
        settle_input();
        std::vector<Event> events = window_.dispatch();
        // Another client pasting OUR text asked in that dispatch: answered
        // now. present() is too late a place for it -- an idle window draws
        // no frame, and the client would wait on its pipe until one came.
        send_clipboard();
        // Only the newest pointer position can change hover, so earlier moves
        // in one batch are dropped (a trackpad sends dozens per frame).
        std::size_t last_move = events.size();
        for (std::size_t i = events.size(); i-- > 0;)
            if (std::holds_alternative<MouseMove>(events[i])) { last_move = i; break; }
        // ...but their MOTION is kept: the delivered move's delta is the sum
        // of the batch's, so on(MouseMove) sees the whole motion.
        Vec2 skipped{};
        const bool dirty_before = dirty_;
        const auto emitted_before = emitted_;
        for (std::size_t i = 0; i < events.size(); ++i) {
            if (auto* mv = std::get_if<MouseMove>(&events[i])) {
                if (i != last_move) { skipped = skipped + mv->delta; ++coalesced_moves_; continue; }
                mv->delta = mv->delta + skipped;
            }
            handle_event(cx, events[i]);
        }
        if (!window_.is_open()) cx.stop(0);
        pump_children(cx);
        if (look()) (void)emit(cx, SightEvent{!away_});
        // Nothing answered this batch -- no hover/press/focus change, no
        // message: no frame will carry it. Forget it NOW: left for the
        // pump-start settle, a booked step (a spinner's next turn, ~1 s off)
        // kept it pending and timed it as a 400-980 ms "lag".
        if constexpr (platform::has<W, platform::cap::measures_photons>)
            if (!events.empty() && !dirty_before && !dirty_ && emitted_ == emitted_before) window_.settle_photon();
        if (!events.empty()) pace_trace(std::holds_alternative<MouseMove>(events.back()) ? "pumped move" : "pumped");
    }

    template <class K>
    void present(K& k) {
        // Remember how to draw this kernel's model, for a window that has to
        // draw from inside an OS modal loop (see attach()). Bound once: the
        // kernel outlives the host's attachment.
        if (!live_kernel_) {
            live_kernel_ = [this, &k] {
                flush_handled(k);
                const auto now = now_();
                last_draw_ = now;
                drawn_slot_ = slot_of(now);
                draw_owed_ = false;
                hold_.drawn();
                hold_until_ = {};
                owed_since_ = {};
                draw(k.model(), [&](std::exception_ptr e) { k.view_faulted(std::move(e)); });
            };
        }
        const bool poll_only = std::exchange(poll_only_, false);
        if (change_due(now_())) { dirty_ = true; change_at_ = -1.0; }   // the scheduled step is this frame
        pace_trace("enter");

        // A window with no fd (Cocoa) is read here on a short poll. When the
        // poll was the only reason we were called, draw only if it brought
        // something; the messages it routed are already folded.
        if ((poll_window_ || !children_.empty()) && cx_ && now_() >= next_poll_) {
            next_poll_ = now_() + poll_period();
            const auto before = emitted_;
            pump_erased();
            if (poll_only && !dirty_ && emitted_ == before && handled_.empty()) return;
        } else if (poll_only && cx_) {
            // A key-repeat wake: read the repeats the window generates.
            const auto before = emitted_;
            pump_erased();
            if (!dirty_ && emitted_ == before && handled_.empty()) return;
        }
        // Handler messages from this pump: into the kernel now. jaal folds
        // them on the very next turn (a message is pending), which draws.
        flush_handled(k);
        sync_lcd();
        take_pastes(k);
        // Font families read on the font lane: into the stack now, and their
        // answers to the kernel -- which folds them on the very next turn. Not
        // drawn this pass: the frame that first shows a new face is drawn
        // after the program has answered it (re-measured a terminal cell).
        if (take_fonts(k)) { draw_owed_ = true; return; }
        // Nobody can see it: what there is to draw is drawn when somebody can.
        // A new size is drawn all the same, for the compositor to have.
        if (unseen() != away_) { if (cx_) { pump_erased(); flush_handled(k); } else (void)look(); }
        if (away_ && !resized_) { dirty_ = true; return; }

        // The frame tick goes straight into the kernel on this thread (no
        // mailbox, no wake syscall) and is folded on the next turn, which
        // jaal runs at once because a message is pending. So the frame is
        // drawn AFTER its tick, not one tick late.
        const auto now = now_();
        sync_display();
        // The widgets' clock (frame_time: blinks, spinners, fades) is display
        // time too, never earlier than it was (a re-anchor must not step back).
        time_ = std::max(time_, std::chrono::duration<double>(display_time(now) - start_).count());
        struct ArmAfter { window_host& h; ~ArmAfter() { h.pace_clock(); } } arm_after{*this};   // every exit below
        // The program is behind a flood (SetBacklog): space the frames so
        // drawing takes at most a quarter of the time, and the rest goes to
        // folding the flood. A frame that rasterises a screen of glyphs never
        // seen before (a firehose of CJK, `cat` of a binary) costs tens of
        // milliseconds; drawn every refresh, it left the program a sliver of
        // each refresh to fold in, and the flood's writer blocked on the pty
        // for it. Input the program acted on still draws at once; nothing is
        // dropped, only spaced: the frame is owed and comes at the deadline.
        if (backlog_ && now < backlog_until_ && !input_since_render_ && last_draw_ != time_point{}) {
            const auto gap = std::clamp(last_draw_cost_ * 3, period_,
                                        std::chrono::duration_cast<duration_t>(std::chrono::milliseconds(100)));
            if (now < last_draw_ + gap && may_put_off(now)) {
                hold_until_ = last_draw_ + gap;
                pace_trace("backlog");
                return;
            }
        }
        // Input that the program acted on, while something animates: its
        // answer usually moves in the frame tick (a smooth scroll, a fade, a
        // drag that scrolls), so waiting for the vblank-grid tick held every
        // such input 0-1 refresh (measured: scroll and the settings fade
        // landed at +5 / +10 ms). With a replacing swapchain a tick NOW costs
        // no latency, so the tick comes now, with the real elapsed dt.
        if (emitted_ != emitted_at_tick_ && input_since_render_ && animating() && !external_loop_ &&
            window_replaces_queued() && (slot_of(now) != drawn_slot_ || draws_in_slot_ < kFreshPerSlot) && now < next_frame_) {
            next_frame_ = now;
            booked_tick_.reset();   // (ahead of the booked one: it serves the refresh it is drawn in -- pacing rule 9)
        }
        if (const auto dt = take_frame()) {
            emitted_at_tick_ = emitted_;
            if (tracked_.animating()) { tracked_.step_all(*dt); dirty_ = true; }
            if (motion_.animating() || morphing_) { motion_dt_ += *dt; morph_dt_ += *dt; dirty_ = true; }
            if (frames_on_ && frame_make_) {
                k.dispatch(frame_make_(*dt));
                tick_pending_ = true;    // the next present draws it
                pace_trace("tick-dispatched");
                return;
            }
        } else if (!std::exchange(tick_pending_, false)) {
            // Output while frames run (a glide, a fade): its change rides the
            // tick due within a refresh (pacing rule 7) -- drawn ahead of it,
            // it took this refresh's present and the tick slipped a refresh.
            // Owed, never dropped: the tick's frame carries it.
            if (pacing::rides_tick(frames_on_ && animating() && !external_loop_, input_since_render_, now,
                                   std::optional<time_point>{next_frame_}, period_) && may_put_off(now)) {
                hold_until_ = next_frame_;   // booked: the tick it rides
                pace_trace("rides-tick");
                return;
            }
            // Not a frame tick: input or a message changed something. The
            // first change in a refresh slot draws NOW (the swapchain shows
            // the newest frame at the next vblank, so nothing waits). More
            // changes in the same slot are held and drawn once, just before
            // the vblank, so that frame carries the freshest input. The draw
            // is owed, never dropped.
            if (const auto at = hold_.decide([&] { return next_draw_at(now); }); now < at && may_put_off(now)) {   // pacing rule 1
                pace_trace("held");
                return;
            }
        }
        const auto slot = slot_of(now);
        // The queue still holds a frame (it missed its vblank, or an early
        // draw this refresh is waiting on it): presenting now would block
        // until that vblank and show a whole refresh late -- and leave the
        // next frame in the same place, so motion stayed a refresh behind
        // for as long as it lasted. Hold the draw to the next late-latch
        // point instead: the queued frame flips meanwhile, this one goes out
        // with the freshest state, and the pipeline is back in step. Never
        // for more than two refreshes (an occluded window's queue may never
        // drain): then the draw goes ahead and the backend waits as before.
        if (window_queue_full() && (held_since_ == time_point{} || now - held_since_ < period_ * 2) && may_put_off(now)) {
            if (held_since_ == time_point{}) held_since_ = now;
            hold_until_ = grid().full_queue_deadline(now);   // pacing rule 5
            // A replacing swapchain is "full" only while the GPU still works
            // on the last frame (macOS: MetalDevice::busy), which ends at no
            // vblank: look again in a millisecond, and draw the moment it is
            // free -- waiting for the latch point idled a slow GPU.
            if (window_replaces_queued()) hold_until_ = std::min(hold_until_, now + std::chrono::milliseconds(1));
            pace_trace("queue-full");
            return;
        }
        hold_until_ = {};
        held_since_ = {};
        owed_since_ = {};
        const bool was_latched = latched_;
        const auto was_slot = drawn_slot_;
        const int was_draws = draws_in_slot_;
        latched_ = (slot == drawn_slot_);   // second draw of a slot: the late one
        draws_in_slot_ = slot == drawn_slot_ ? draws_in_slot_ + 1 : 1;
        draw_owed_ = false;
        hold_.drawn();
        last_draw_ = now;
        drawn_slot_ = slot;
        const std::uint64_t skipped_before = frames_skipped();
        pace_trace("draw");
        draw(k.model(), [&](std::exception_ptr e) { k.view_faulted(std::move(e)); });
        // The window found it pixel-identical to what is on screen and sent
        // nothing: no frame reached the compositor, so this refresh's budget
        // is untouched. Without this a keypress's own draw (the shell has not
        // echoed yet: nothing changed) used up the slot, and the echo a moment
        // later waited for the late-latch point -- ~8 ms of every keystroke.
        if (frames_skipped() != skipped_before) {
            latched_ = was_latched;
            drawn_slot_ = was_slot;
            draws_in_slot_ = was_draws;
        }
    }

    // MAYAG_PACE_TRACE=1: every present() decision, one line each (stderr).
    void pace_trace(const char* what) const {
        static const bool on = [] { const char* e = std::getenv("MAYAG_PACE_TRACE"); return e && *e && *e != '0'; }();
        if (!on) return;
        const auto now = now_();
        const auto ms = [&](time_point t) { return t == time_point{} ? -1.0 : std::chrono::duration<double, std::milli>(t - now).count(); };
        const auto hint = wait_hint();
        ::mayag::diag::say("pace %.3f %-16s dirty %d owed %d input %d anim %d frames_on %d  next_draw %+.2f  next_frame %+.2f  hold_until %+.2f  owes %d  hint %.2f\n",
                           std::chrono::duration<double, std::milli>(now - start_).count(), what, dirty_ ? 1 : 0, draw_owed_ ? 1 : 0,
                           input_since_render_ ? 1 : 0, animating() ? 1 : 0, frames_on_ ? 1 : 0, ms(next_draw_at(now)), ms(next_frame_),
                           ms(hold_until_), owes_frame() ? 1 : 0, hint ? static_cast<double>(hint->count()) / 1e6 : -1.0);
    }

    [[nodiscard]] bool window_replaces_queued() const noexcept {
        if constexpr (platform::has<W, platform::cap::replaces_queued_frames>)
            return window_.replaces_queued_frames();
        else return false;
    }
    [[nodiscard]] bool window_queue_full() noexcept {
        if constexpr (platform::has<W, platform::cap::reports_queue_full>)
            return cfg_.vsync && window_.frame_queue_full();
        else return false;
    }
    /// A window whose frames queue one deep behind the vblank (it reports a
    /// full queue, and does not replace a queued frame): see next_draw_at.
    [[nodiscard]] bool one_deep_queue() const noexcept {
        if constexpr (platform::has<W, platform::cap::reports_queue_full>) return !window_replaces_queued();
        else return false;
    }

    [[nodiscard]] std::uint64_t frames_skipped() const noexcept {
        if constexpr (platform::has<W, platform::cap::counts_skipped_frames>) return window_.frames_skipped();
        else return 0;
    }

    /// The earliest a non-tick draw may happen.
    ///
    /// A swapchain that REPLACES a queued frame (MAILBOX) shows the newest
    /// frame at the vblank whenever it was drawn, so a change is drawn the
    /// moment it lands -- holding it for a latch point only adds latency
    /// (measured: half of all keystrokes waited 10-25 ms for it, because the
    /// cursor's frame tick had already drawn in that refresh). Bounded at
    /// kFreshPerSlot frames a refresh, then the next refresh.
    ///
    /// Otherwise (FIFO: every frame queues): now in a fresh slot; the slot's
    /// late-latch point after its first draw; the next slot after its late
    /// one. So at most two frames per refresh, the second carrying the
    /// freshest input just before the vblank.
    [[nodiscard]] time_point next_draw_at() const noexcept { return next_draw_at(now_()); }
    [[nodiscard]] time_point next_draw_at(time_point now) const noexcept {
        // vsync off (async/tearing presents): a frame is shown the moment it
        // is submitted, so holding it for a vblank only adds latency.
        if (!cfg_.vsync) return now;
        // the first frame: none is queued before it, and nothing shows until it
        if (last_draw_ == time_point{}) return now;
        // pacing rule 1, for every queue model: a held draw keeps the deadline
        // it was held for; a timer waking a hair past it draws now.
        if (hold_.held()) return hold_.deadline();
        // a full queue (see present()): its deadline, kept past a late wake
        if (hold_until_ != time_point{}) return std::max(now, hold_until_);
        // A one-deep FIFO queue (Win32 flip model, latency 1): a second
        // present in a refresh waits behind the first and shows a refresh
        // LATER -- the old "draw now, then a late draw before the vblank"
        // plan put every second frame there (typing p90 a refresh late,
        // scroll flipping between ~5 and ~22 ms present->glass). So: ONE
        // present per refresh, at that refresh's late-latch point. Drawing
        // earlier would reach the glass at the same vblank, so waiting costs
        // nothing -- and the frame carries every input up to the deadline.
        // Past the deadline, the frame belongs to the next refresh.
        if (one_deep_queue()) return grid().one_deep_deadline(now, drawn_slot_);   // pacing rule 4
        if (slot_of(now) != drawn_slot_) return now;
        if (window_replaces_queued()) return draws_in_slot_ < kFreshPerSlot ? now : slot_start(drawn_slot_ + 1);
        if (latched_) return slot_start(drawn_slot_ + 1);
        return std::max(now, latch_point(drawn_slot_));
    }

    // ── the display clock ───────────────────────────────────────────────
    // Refresh slots are counted from a vblank the compositor reported; with
    // no report yet, from start-up at 60 Hz. Slot n runs [vblank + n*period,
    // vblank + (n+1)*period).

    /// The display grid, as pacing.hpp's pure rules see it (tests/test_pacing.cpp).
    [[nodiscard]] pacing::Grid<time_point> grid() const noexcept { return {vblank_, period_, latch_margin()}; }
    [[nodiscard]] std::int64_t slot_of(time_point t) const noexcept { return grid().slot_of(t); }
    [[nodiscard]] time_point slot_start(std::int64_t n) const noexcept { return grid().slot_start(n); }
    [[nodiscard]] time_point latch_point(std::int64_t n) const noexcept { return grid().latch_point(n); }
    /// The window's margin when it knows one (macOS learns WindowServer's,
    /// capping it at half a refresh; Win32 learns DWM's, which can sit
    /// earlier), bounded at 3/4 of a refresh; else the fixed default capped
    /// at a quarter.
    [[nodiscard]] duration_t latch_margin() const noexcept {
        if constexpr (platform::has<W, platform::cap::latches_late>)
            return std::min<duration_t>(
                std::chrono::duration_cast<duration_t>(window_.latch_margin()), period_ * 3 / 4);
        else
            return std::min<duration_t>(std::chrono::duration_cast<duration_t>(kLatchMargin), period_ / 4);
    }
    void sync_display() {
        if (clock_seq_ != 0) return;   // the compositor's clock is ticking: it is the authority
        // A window reports vblanks on the REAL clock; under a simulated
        // clock they are meaningless, and the 60 Hz default grid is used.
        if constexpr (platform::has<W, platform::cap::reports_display_timing> && std::same_as<time_point, std::chrono::steady_clock::time_point>) {
            const auto t = window_.display_timing();
            if (!t || t->seq == display_seq_) return;   // nothing new
            display_seq_ = t->seq;
            // Re-express the last draw's slot against the new anchor, so a
            // re-anchor can't make an already-drawn slot look fresh.
            const auto drawn_at = drawn_slot_ >= 0 ? slot_start(drawn_slot_) : time_point{};
            vblank_ = t->vblank;
            if (t->period.count() > 0) period_ = std::chrono::duration_cast<duration_t>(t->period);
            if (drawn_slot_ >= 0) drawn_slot_ = slot_of(drawn_at + period_ / 2);
        }
    }

    // ── the frame schedule ─────────────────────────────────────────────
    // ONE answer to "when is present() next owed?": frame_due(). owes_frame()
    // is `due <= now`, wait_hint() sleeps until `due`, present_due() hands it
    // to jaal, which holds the loop to it (jaal::frame_deadline). No two of
    // them can disagree. They used to be separate code, each deciding from
    // `now`: wait_hint woke the loop for the latch point, and owes_frame,
    // asked from the wake a hair later, said "past the latch: next refresh"
    // -- every refresh. A hover change (dirty, model unchanged) then waited
    // for some unrelated message to draw it: Win32 hover->draw p50 450 ms,
    // max 1 s. After: p50 13 ms, max 17 ms (by hand, 6 hovers).
    //
    // The rule that makes it hold: a draw's deadline is the one present()
    // BOOKED (hold_, hold_until_), or now. It is never re-derived from the
    // clock here -- unbooked, present() is called and books it.

    /// The deadline present() booked for the owed draw, if it booked one:
    /// the later of the two, as the last put-off is the one that binds (a
    /// held deadline that passed, then a backlog gap, is due at the gap --
    /// taking the held one would ask present() again at once, every turn).
    [[nodiscard]] std::optional<time_point> booked_draw() const noexcept {
        std::optional<time_point> at;
        if (hold_.held()) at = hold_.deadline();
        if (hold_until_ != time_point{} && (!at || hold_until_ > *at)) at = hold_until_;
        return at;
    }

    /// Every draw present() puts off asks here first. A put-off draw is
    /// owed, its deadline booked by the caller -- and bounded: past
    /// kMaxPutOff it is put off no longer. Each pacing rule alone defers a
    /// draw at most a refresh or two (a backlog gap: 100 ms); a chain of
    /// them that keeps a frame off the screen longer is a pacing bug, and
    /// gets one line on stderr instead of a frozen highlight.
    [[nodiscard]] bool may_put_off(time_point now) {
        if (owed_since_ == time_point{}) owed_since_ = now;
        if (now - owed_since_ <= kMaxPutOff) {
            draw_owed_ = true;
            return true;
        }
        if (!put_off_warned_) {
            put_off_warned_ = true;
            ::mayag::diag::say("mayag: a frame was put off %.0f ms (limit %lld) -- a pacing bug; drawing it now\n",
                               std::chrono::duration<double, std::milli>(now - owed_since_).count(),
                               static_cast<long long>(kMaxPutOff.count()));
        }
        return false;
    }

    /// When a frame is next owed; now or earlier = owed now.
    [[nodiscard]] std::optional<time_point> frame_due(time_point now) const noexcept {
        if (away_ && !resized_) return paste_ready() || font_ready() ? std::optional{now} : std::nullopt;
        if (window_wants_redraw()) return booked_draw().value_or(now);   // booked: asking sooner only puts it off again
        if (paste_ready()) return now;   // the clipboard lane has the text: fold its paste
        if (font_ready()) return now;    // a font family is read: into the stack, then its answer
        if (external_loop_ && tick_pending_) return now;   // a display-link frame draws now
        std::optional<time_point> at;
        const auto soonest = [&](time_point t) { if (!at || t < *at) at = t; };
        // presentation state changed under the model (hover, focus), a draw
        // present() put off, or a scheduled step that has come
        if (dirty_ || draw_owed_ || change_due(now)) soonest(booked_draw().value_or(now));
        // A scheduled step (a spinner's next glyph, the busy ring's next
        // turn): exactly then -- also under a foreign loop, whose display
        // link drives only animation frames. Without it a spinner with
        // nothing else animating moved only when something unrelated woke
        // the loop (macOS: the tab spinner's "lag").
        else if (change_at_ >= 0.0 && !(external_loop_ && animating())) soonest(change_point());
        // the frame clock's next tick (a foreign loop's display link ticks itself)
        if (!external_loop_ && animating()) soonest(next_frame_);
        return at;
    }

    /// For jaal's loop (jaal::frame_deadline): the same answer, absolute.
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> present_due() const noexcept
        requires std::same_as<time_point, std::chrono::steady_clock::time_point>
    {
        return frame_due(now_());
    }

    /// Owed when the frame clock is running and its tick is due, a spring is
    /// moving, or presentation state (hover, focus) changed under the model.
    [[nodiscard]] bool owes_frame() const noexcept {
        const auto now = now_();
        if (const auto due = frame_due(now); due && *due <= now) return true;
        // fd-less window: time to look. Remembered so present() can skip the
        // draw when the look finds nothing. (jaal skips this call when the
        // model changed, so a stale flag can't suppress a real frame.)
        poll_only_ = (poll_window_ || !children_.empty()) && now >= next_poll_;
        // A held key's repeat is due (Wayland repeats client-side): pump.
        if (const double rep = window_repeat_in(); rep >= 0.0 && rep <= 0.0) poll_only_ = true;
        return poll_only_;
    }

    /// Seconds until the window's next key repeat; negative when none.
    [[nodiscard]] double window_repeat_in() const noexcept {
        if constexpr (platform::has<W, platform::cap::repeats_keys>) return window_.seconds_until_repeat();
        else return -1.0;
    }

    /// End of a turn: if no frame is owed, the input waiting for one got
    /// none -- the program folded it and the picture didn't change (a
    /// pointer moving over text). The photon meter forgets such motion
    /// rather than timing the wait for some later, unrelated frame.
    void settle_input() noexcept {
        if constexpr (platform::has<W, platform::cap::measures_photons>) {
            if (dirty_ || draw_owed_ || change_due(now_()) || animating() || window_wants_redraw()) return;
            window_.settle_photon();
        }
    }

    [[nodiscard]] std::optional<std::chrono::nanoseconds> wait_hint() const noexcept {
        using ns = std::chrono::nanoseconds;
        auto hint = wait_hint_inner();
        // A clipboard read in flight can't wake the loop itself (it is a
        // future, not a message): look again every millisecond until it lands.
        if (!pastes_.empty() || !data_pastes_.empty() || !font_jobs_.empty() || !fonts_done_.empty()) hint = hint ? std::min(*hint, ns{1'000'000}) : ns{1'000'000};
        const double rep = window_repeat_in();
        if (rep < 0.0) return hint;
        const ns r{static_cast<std::int64_t>(rep * 1e9)};
        return hint ? std::min(*hint, r) : r;
    }

    [[nodiscard]] std::optional<std::chrono::nanoseconds> wait_hint_inner() const noexcept {
        using ns = std::chrono::nanoseconds;
        const auto now = now_();
        // The frame schedule, in nanoseconds so a late-latch wake lands on
        // time, not up to 1 ms late.
        std::optional<ns> hint;
        if (const auto due = frame_due(now)) hint = std::max(std::chrono::duration_cast<ns>(*due - now), ns{0});
        const auto sooner = [&](ns d) { hint = hint ? std::min(*hint, d) : d; };
        // Looks, not frames (owes_frame() answers them from stored times):
        // the window is waiting on something (the GPU coming up) and will
        // want a redraw when it lands; look again soon.
        if (!away_ && window_redraw_pending()) {
            if constexpr (platform::has<W, platform::cap::times_redraw>) sooner(window_.redraw_poll());
            else sooner(ns{2'000'000});
        }
        // Wayland wakes us through its fd. A window with none (Cocoa) has to
        // be asked: poll it often enough that input feels instant.
        if (!external_loop_ && !animating() && (poll_window_ || !children_.empty()))
            sooner(std::chrono::duration_cast<ns>(poll_period()));
        return hint;
    }

    // Optional window hooks: wants_redraw() (redraw now: its renderer
    // changed) and redraw_pending() (it will want one soon).
    [[nodiscard]] bool window_wants_redraw() const noexcept {
        if constexpr (platform::has<W, platform::cap::asks_for_redraw>)
            return window_.wants_redraw() || std::ranges::any_of(children_, [](const auto& s) { return s->win.wants_redraw(); });
        else return false;
    }
    [[nodiscard]] bool window_redraw_pending() const noexcept {
        if constexpr (platform::has<W, platform::cap::owes_redraw>)
            return window_.redraw_pending() || std::ranges::any_of(children_, [](const auto& s) { return s->win.redraw_pending(); });
        else return false;
    }

    // The frame clock. One per program; jaal starts it when subscribe()
    // returns on_frame and stops it when it doesn't.
    template <class Msg>
    void start_source(const fx::on_frame::type<Msg>& p, const fx::on_frame::key_type&,
                      jaal::Sink<Msg>) {
        frame_make_ = p.make;
        frames_on_ = true;
        last_tick_.reset();
        booked_tick_.reset();
        sync_display();
        next_frame_ = now_();   // the first tick at once, then on vblank
    }
    void stop_source(std::type_identity<fx::on_frame>, const fx::on_frame::key_type&) {
        frames_on_ = false;
        frame_make_ = nullptr;
    }

    void handle(const SetTitle& e)       { window_.set_title(e.title); }
    void handle(const WriteClipboard& e) { window_.set_clipboard(e.text); }
    /// The clipboard, read OFF the UI thread where the window can (Win32: a
    /// read waits on the clipboard owner, and a hung owner would freeze the
    /// frame). The read runs on the clipboard lane -- its own worker, so a
    /// wedged owner can't hold up the world lane's pty writes -- and `make`
    /// runs here, on the loop, when the text is in: the paste lands a step
    /// later (well under a millisecond). Scripted windows read inline.
    template <class Msg>
    std::optional<Msg> handle(ReadClipboard<Msg> e) {
        if constexpr (platform::has<W, platform::cap::pipes_clipboard> &&
                      !platform::has<W, platform::cap::scripted> && std::same_as<Msg, typename P::Msg>) {
            // The window asks the owner for its text (a request, on this
            // thread, as Wayland wants); the pipe is read on the clipboard
            // lane. Ours already (fd -1): the local copy, now.
            const int fd = window_.clipboard_read_fd();
            if (fd < 0) return e.make(window_.get_clipboard());
            if (!clip_lane_) clip_lane_.emplace(1u);
            pastes_.push_back({std::move(e.make),
                               clip_lane_->submit(+[](std::stop_token, int f) { return W::read_clipboard_fd(f); }, fd)});
            return std::nullopt;
        } else if constexpr (platform::has<W, platform::cap::reads_clipboard_anywhere> &&
                      !platform::has<W, platform::cap::scripted> && std::same_as<Msg, typename P::Msg>) {
            if (!clip_lane_) clip_lane_.emplace(1u);
            pastes_.push_back({std::move(e.make),
                               clip_lane_->submit(+[](std::stop_token) { return W::read_clipboard_anywhere(); })});
            return std::nullopt;
        } else {
            return e.make(window_.get_clipboard());
        }
    }
    /// The primary selection, where the window has one.
    void handle(const WritePrimary& e) {
        if constexpr (requires { window_.set_primary(std::string_view{}); }) window_.set_primary(e.text);
        else (void)e;
    }
    /// Read as the clipboard is: the owner asked on this thread, its pipe
    /// read on the clipboard lane. No primary selection here: "".
    template <class Msg>
    std::optional<Msg> handle(ReadPrimary<Msg> e) {
        if constexpr (requires { { window_.primary_read_fd() } -> std::same_as<int>; } &&
                      platform::has<W, platform::cap::pipes_clipboard> &&
                      !platform::has<W, platform::cap::scripted> && std::same_as<Msg, typename P::Msg>) {
            const int fd = window_.primary_read_fd();
            if (fd < 0) return e.make(window_.get_primary());
            if (!clip_lane_) clip_lane_.emplace(1u);
            pastes_.push_back({std::move(e.make),
                               clip_lane_->submit(+[](std::stop_token, int f) { return W::read_clipboard_fd(f); }, fd)});
            return std::nullopt;
        } else if constexpr (requires { { window_.get_primary() } -> std::convertible_to<std::string>; }) {
            return e.make(window_.get_primary());
        } else {
            return e.make(std::string{});
        }
    }
    /// Several types onto the clipboard (an image and its text); a window
    /// that knows only text takes the text.
    void handle(const WriteClipboardData& e) {
        if constexpr (requires { window_.set_clipboard_data(e.items); }) {
            window_.set_clipboard_data(e.items);
        } else {
            for (const auto& it : e.items)
                if (clip_text_type(it.mime)) { window_.set_clipboard(it.data); break; }
        }
    }
    /// The clipboard by type: the types now (on this thread, from the
    /// window), the wanted data read on the clipboard lane as a text paste
    /// is -- one pipe per type, read in turn. Ours (or a scripted window's):
    /// at once. A window that knows only text answers as text/plain.
    template <class Msg>
    std::optional<Msg> handle(ReadClipboardData<Msg> e) {
        if constexpr (requires { window_.clipboard_types(); window_.clipboard_own(std::string_view{}); }) {
            ClipboardData d;
            const std::vector<std::string> offered = window_.clipboard_types();
            d.types = clip_public_types(offered);
            std::vector<std::pair<std::string, std::string>> picks;   // (asked, offered)
            for (const auto& w : e.wanted) {
                if (std::ranges::any_of(picks, [&](const auto& p) { return p.first == w; })) continue;
                if (auto o = clip_match(w, offered)) picks.emplace_back(w, std::move(*o));
            }
            if (picks.empty()) return e.make(std::move(d));
            if (window_.clipboard_own(picks.front().second)) {   // ours: at once
                for (const auto& [a, o] : picks) d.items.push_back(ClipItem{a, window_.clipboard_own(o).value_or(std::string{})});
                return e.make(std::move(d));
            }
            if constexpr (requires { window_.clipboard_read_fd(std::string_view{}); } && platform::has<W, platform::cap::pipes_clipboard> &&
                          !platform::has<W, platform::cap::scripted> && std::same_as<Msg, typename P::Msg>) {
                std::vector<int> fds;
                std::vector<std::string> asked;
                for (const auto& [a, o] : picks) { fds.push_back(window_.clipboard_read_fd(o)); asked.push_back(a); }
                if (!clip_lane_) clip_lane_.emplace(1u);
                data_pastes_.push_back(DataPaste{std::move(e.make), std::move(d), std::move(asked),
                                                 clip_lane_->submit(+[](std::stop_token, std::vector<int> f) {
                                                     std::vector<std::string> out;
                                                     for (const int x : f) out.push_back(x < 0 ? std::string{} : W::read_clipboard_fd(x));
                                                     return out;
                                                 }, std::move(fds))});
                return std::nullopt;
            } else {
                return e.make(std::move(d));
            }
        } else {
            std::vector<std::string> want = std::move(e.wanted);
            return handle(ReadClipboard<Msg>{[make = std::move(e.make), want = std::move(want)](std::string s) {
                ClipboardData d;
                if (!s.empty()) {
                    d.types = {"text/plain"};
                    for (const auto& w : want)
                        if (clip_text_type(w)) { d.items.push_back(ClipItem{w, std::move(s)}); break; }
                }
                return make(std::move(d));
            }});
        }
    }
    /// A font family into a role (effects.hpp, LoadFont): the files are read
    /// on the font lane, one worker, in order; the faces join the stack in
    /// take_fonts(), between frames, and `done` is folded before the first
    /// frame that draws them. A family loaded before comes from the cache at
    /// once. Scripted windows load inline (deterministic tests).
    template <class Msg>
    std::optional<Msg> handle(LoadFont<Msg> e) {
        static_assert(std::same_as<Msg, typename P::Msg>, "LoadFont answers with the program's Msg");
        if (font_trace()) ::mayag::diag::say("mayag: font  ask   role %zu  '%s'%s\n", index_of(e.role), e.family.c_str(), e.all_cuts ? "" : " (regular)");
        if (e.fallbacks) {   // a role's fallback list: every family on the list, then attach_fallbacks
            std::string key = "\x03" + e.family;
            const std::uint64_t seq = fallback_latest_[index_of(e.role)] = ++font_seq_;
            if (fallbacks_loaded_.contains(key) || platform::has<W, platform::cap::scripted>) {
                if (!fallbacks_loaded_.contains(key)) fallbacks_loaded_[key] = typo::system::load_fallbacks(e.family);
                fonts_done_.push_back({e.role, std::move(key), std::move(e.done), seq, true});
                return std::nullopt;
            }
            if (!font_lane_) font_lane_.emplace(1u);
            font_jobs_.push_back({e.role, std::move(key), std::move(e.done),
                                  font_lane_->submit(+[](std::stop_token, std::string list) {
                                      return FontBox{nullptr, typo::system::load_fallbacks(list)};
                                  }, std::move(e.family)), seq, true});
            return std::nullopt;
        }
        std::string key = font_key(e.family, e.all_cuts);
        const std::uint64_t seq = font_latest_[index_of(e.role)] = ++font_seq_;
        // loaded before, or a scripted window (deterministic): ready now, but
        // attached in take_fonts like any other, so the face and its answer
        // land together, before the next view()
        if (fonts_loaded_.contains(key) || platform::has<W, platform::cap::scripted>) {
            if (!fonts_loaded_.contains(key)) fonts_loaded_[key] = typo::system::load_family(e.family, e.all_cuts);
            fonts_done_.push_back({e.role, std::move(key), std::move(e.done), seq});
            return std::nullopt;
        }
        if (!font_lane_) font_lane_.emplace(1u);
        font_jobs_.push_back({e.role, std::move(key), std::move(e.done),
                              font_lane_->submit(+[](std::stop_token, std::string fam, bool all) {
                                  auto f = std::make_unique<typo::system::LoadedFamily>(typo::system::load_family(fam, all));
                                  if (font_trace()) ::mayag::diag::say("mayag: font  read  '%s'  %zu cuts\n", fam.c_str(), f->cuts.size());
                                  return FontBox{std::move(f), {}};
                              }, std::move(e.family), e.all_cuts), seq});
        return std::nullopt;
    }
    /// mayag::run: the world, in Cmd order, on the WORLD LANE (see effects.hpp):
    /// one worker, FIFO, so effects keep their order and a frame never waits
    /// on I/O. Its answer comes back through the kernel's sink and is folded
    /// on a later step. A scripted host (headless, simulated) turns the lane
    /// off and runs the body here, answering in this step, so tests stay
    /// deterministic (decided by the window type: see world_lane_on_).
    template <class Msg>
    std::optional<Msg> handle(Run<Msg> e, jaal::Sink<Msg> answer) {
        if (!world_lane_on_) return e.go();
        if (!world_lane_) world_lane_.emplace(1u);
        ++world_posted_;
        world_lane_->post(+[](std::stop_token, Run<Msg> r, jaal::Sink<Msg> out) {
            try {
                if (auto m = r.go()) (void)out.send(std::move(*m));
            } catch (const std::exception& x) {
                ::mayag::diag::say("mayag: a world effect threw: %s (its answer is dropped)\n", x.what());
            } catch (...) {
                ::mayag::diag::say("mayag: a world effect threw (its answer is dropped)\n");
            }
        }, std::move(e), std::move(answer));
        return std::nullopt;
    }
    /// Run world effects on the calling thread instead of the world lane: for
    /// a scripted driver that steps the program by hand. Never for a window a
    /// person uses.
    void run_world_inline(bool on) noexcept { world_lane_on_ = !on; }
    /// World effects handed to the lane so far (0 when they run inline).
    [[nodiscard]] std::uint64_t world_posted() const noexcept { return world_posted_; }
    void handle(const SetCursor& e)      { show_cursor(window_, e.shape); }
    void handle(const SetFontFeatures& e) {
        if (!cfg_.fonts) return;
        const auto before = cfg_.fonts->generation();
        cfg_.fonts->set_features(e.role, typo::parse_features(e.features));
        if (cfg_.fonts->generation() != before) { memos_.forget_all(); dirty_ = true; }
    }
    void handle(const SetTextLook& e) {
        if (!cfg_.fonts) return;
        const auto before = cfg_.fonts->generation();
        cfg_.fonts->set_look(e.thin ? typo::TextLook::portable() : typo::TextLook::standard());
        if (cfg_.fonts->generation() != before) { memos_.forget_all(); dirty_ = true; }
    }
    void handle(const SetTextLcd& e) {
        lcd_want_ = e.mode == 1 ? typo::LcdMode::rgb : e.mode == 2 ? typo::LcdMode::bgr : typo::LcdMode::off;
        sync_lcd();
    }
    void handle(const SetBacklog& e) {
        backlog_ = e.on;
        // it lapses unless renewed: a program that stops saying so (its
        // flood's source went away) never leaves frames spaced
        backlog_until_ = now_() + std::chrono::duration_cast<duration_t>(std::chrono::milliseconds(250));
        if (!backlog_) hold_until_ = {};   // caught up: the owed frame comes now
    }
    /// Subpixel text is on when asked for AND this window's renderer can
    /// blend it; checked every pump, because the renderer can change under
    /// the app (the GPU path is adopted a moment after the first frame).
    void sync_lcd() {
        if (!cfg_.fonts || (lcd_want_ == typo::LcdMode::off && cfg_.fonts->config().lcd == typo::LcdMode::off)) return;
        typo::LcdMode eff = lcd_want_;
        if constexpr (requires { window_.lcd_text(); }) {
            if (!window_.lcd_text()) eff = typo::LcdMode::off;
        } else {
            eff = typo::LcdMode::off;
        }
        const auto before = cfg_.fonts->generation();
        cfg_.fonts->set_lcd(eff);
        if (cfg_.fonts->generation() != before) { memos_.forget_all(); dirty_ = true; }
    }
    void handle(const SetFullscreen& e) {
        if constexpr (platform::has<W, platform::cap::fullscreens>) window_.set_fullscreen(e.on);
    }
    void handle(const WindowAction& e) {
        using K = WindowAction::Kind;
        switch (e.kind) {
            case K::move:
                // The press that started it no longer drags inside the app.
                if constexpr (platform::has<W, platform::cap::manages_itself>) { window_.begin_move(); input_.cancel_press(); }
                break;
            case K::minimize:
                if constexpr (platform::has<W, platform::cap::manages_itself>) window_.minimize();
                break;
            case K::toggle_maximize:
                if constexpr (platform::has<W, platform::cap::manages_itself>) window_.toggle_maximize();
                break;
            case K::activate:
                if constexpr (requires { window_.activate(e.token); }) window_.activate(e.token);
                break;
        }
    }
    void handle(const FocusNode& e) {
        if (e.step != 0) {
            input_.focus_next(focus_scope(), e.step < 0, cfg_.keyboard_navigation);
            reveal_focus();
        } else {
            input_.set_focus_visible(e.node_id);
        }
        dirty_ = true;
    }
    void handle(const PatchImage& e) {
        const auto& p = e.patch.get();
        bool done = false;
        // Nothing to patch in place (a keyframe, a frame that changed most of
        // the image): it is the whole picture. update_image_regions() of no
        // rects "succeeds", which skipped the upload and left every refresh
        // and video frame after the first one off screen.
        const bool partial = !p.rects.empty() || p.move;
        bool moved = !p.move;
        if constexpr (platform::has<W, platform::cap::moves_image_rows>)
            if (p.move) moved = window_.move_image_rows(e.id, (*p.move)[0], (*p.move)[1], (*p.move)[2], (*p.move)[3], (*p.move)[4]);
        if constexpr (platform::has<W, platform::cap::patches_images>)
            if (partial && moved) done = window_.update_image_regions(e.id, p.width, p.height, p.rects, p.pixels);
        if (!done && p.whole) {
            if constexpr (platform::has<W, platform::cap::uploads_images>)
                window_.upload_image(e.id, std::shared_ptr<const ImageData>(
                                               std::make_shared<jaal::shared<ImageData>>(*p.whole), &p.whole->get()));
        }
        dirty_ = true;
    }
    void handle(const UploadImage& e) {
        if constexpr (platform::has<W, platform::cap::uploads_images>) {
            // shared<T> holds a shared_ptr<const T>; alias it without a copy.
            std::shared_ptr<const ImageData> img(std::make_shared<jaal::shared<ImageData>>(e.image), &e.image.get());
            window_.upload_image(e.id, img);
            // an image belongs to the app, not to one window: child windows
            // draw image(id) too, now and when they open later
            std::erase_if(images_, [&](const auto& kv) { return kv.first == e.id; });
            images_.emplace_back(e.id, img);
            for (auto& s : children_) { s->win.upload_image(e.id, img); s->dirty = true; }
            dirty_ = true;
        }
    }
    void handle(const ReleaseImage& e) {
        if constexpr (platform::has<W, platform::cap::uploads_images>) {
            window_.release_image(e.id);
            std::erase_if(images_, [&](const auto& kv) { return kv.first == e.id; });
            for (auto& s : children_) { s->win.release_image(e.id); s->dirty = true; }
            dirty_ = true;
        }
    }

    void release() {
        reg_.reset(); cx_ = nullptr; stop_ = nullptr; children_.clear();
        drain_world();
    }

    /// Wait (bounded) for the world lane to finish what it was given: the
    /// program is ending, and `batch(save, quit)` must still save. A wedged
    /// effect is abandoned after the grace instead of hanging the exit.
    void drain_world(std::chrono::milliseconds grace = std::chrono::milliseconds(2000)) {
        if (!world_lane_) return;
        auto done = world_lane_->submit(+[](std::stop_token) {});   // FIFO: done = all before it done
        if (!done.wait_for_at_root(grace))
            ::mayag::diag::say("mayag: a world effect was still running %lld ms after exit; abandoned\n",
                               static_cast<long long>(grace.count()));
        world_lane_.reset();
    }

    // ── child windows ────────────────────────────────────────────────────────────
    //
    // A program that declares `windows(model)` gets one Surface per
    // WindowSpec: a window of the same platform type, with its own tree,
    // overlays, interaction state and transitions. See sources.hpp.

    static constexpr bool has_children = requires(const typename P::Model& m) {
        { P::windows(m) } -> std::convertible_to<std::vector<WindowSpec>>;
        { P::window_view(m, std::uint64_t{}) } -> std::convertible_to<Node>;
    };

    struct Surface {
        WindowSpec    spec;
        W             win;
        Node          tree{};
        DrawList      draws{};
        Interaction   input{};
        OverlayList   overlays;
        TrackedSet    tracked;
        StyleMotion   motion{};
        std::unordered_set<std::uint64_t> seen{};
        bool          seen_valid = false;
        std::optional<std::uint64_t> press_layer;
        CursorShape   cursor = CursorShape::arrow;
        Vec2          size{};
        float         dpi = 1.0f;
        bool          dirty = true;
        bool          moving = false;   ///< transitions / tracked springs in flight
        double        motion_dt = 0.0;
        Rect          atlas_owed{}, color_owed{};   ///< glyph uploads this window's GPU still needs
        std::uint32_t atlas_gen = 0;
        explicit Surface(WindowSpec s, W w) : spec(std::move(s)), win(std::move(w)) {}
    };

    [[nodiscard]] std::size_t child_count() const noexcept { return children_.size(); }
    /// A child window by its WindowSpec id (tests, screenshots).
    [[nodiscard]] W* child_window(std::uint64_t id) noexcept {
        for (auto& s : children_) if (s->spec.id == id) return &s->win;
        return nullptr;
    }
    [[nodiscard]] std::optional<Rect> child_node_rect(std::uint64_t id, std::uint64_t node) const {
        for (const auto& s : children_) {
            if (s->spec.id != id) continue;
            for (const auto& o : s->overlays.items()) if (const Node* n = o.content.find(node)) return n->frame();
            if (const Node* n = s->tree.find(node)) return n->frame();
        }
        return std::nullopt;
    }
    [[nodiscard]] bool children_animating() const noexcept {
        for (const auto& s : children_) if (s->moving) return true;
        return false;
    }

  private:
    /// What a child names its parent by, where the platform has such a thing
    /// (Wayland: an xdg-foreign handle); empty otherwise.
    [[nodiscard]] std::string parent_handle() {
        if constexpr (requires { { window_.foreign_handle() } -> std::convertible_to<std::string>; })
            return window_.foreign_handle();
        else
            return {};
    }

    /// Open / retitle / close child windows to match the model.
    void reconcile_children(const typename P::Model& model) {
        if constexpr (has_children) {
            const std::vector<WindowSpec> want = P::windows(model);
            std::erase_if(children_, [&](const std::unique_ptr<Surface>& s) {
                const bool keep = std::ranges::any_of(want, [&](const WindowSpec& w) { return w.id == s->spec.id; });
                if (!keep) s->win.close();
                return !keep;
            });
            for (const auto& w : want) {
                if (w.id == 0) continue;
                auto it = std::ranges::find_if(children_, [&](const auto& s) { return s->spec.id == w.id; });
                if (it != children_.end()) {
                    if ((*it)->spec.title != w.title) { (*it)->win.set_title(w.title); (*it)->spec.title = w.title; }
                    continue;
                }
                auto opened = W::open(platform::WindowConfig{.title = w.title, .app_id = cfg_.app_id, .size = w.size, .min_size = w.min_size,
                                                             .resizable = w.resizable,
                                                             .decorated = true, .transparent = false, .vsync = cfg_.vsync,
                                                             .background = theme_.background, .child = true,
                                                             .parent = parent_handle()});
                if (!opened) continue;
                auto s = std::make_unique<Surface>(w, std::move(*opened));
                // the main window's loop reads the app's event queue and hands
                // each event to the window it belongs to
                if constexpr (platform::has<W, platform::cap::shares_event_queue>) {
                    window_.enroll();
                    s->win.set_pull(false);
                    s->win.enroll();
                }
                s->win.set_atlas_source(&cfg_.fonts->atlas());
                s->win.set_coverage_sampler(&bindings_->sampler);
                s->input.set_multi_click_interval(s->win.double_click_interval());
                s->size = s->win.size();
                s->dpi = s->win.dpi_scale();
                // a new GPU texture: the whole atlas is owed
                const auto& a = cfg_.fonts->atlas();
                s->atlas_owed = Rect{0, 0, static_cast<float>(a.width()), static_cast<float>(a.height())};
                s->color_owed = s->atlas_owed;
                s->atlas_gen = a.generation();
                if constexpr (platform::has<W, platform::cap::uploads_images>)
                    for (const auto& [img_id, img] : images_) s->win.upload_image(img_id, img);
                children_.push_back(std::move(s));
                dirty_ = true;
            }
        }
    }

    /// Child-window input: gestures against its tree, raw events wrapped.
    template <class Cx>
    void pump_children(Cx& cx) {
        if constexpr (has_children) {
            for (std::size_t k = 0; k < children_.size(); ++k) {
                Surface* s = children_[k].get();
                std::vector<Event> evs = s->win.dispatch();
                std::size_t last_move = evs.size();
                for (std::size_t i = evs.size(); i-- > 0;)
                    if (std::holds_alternative<MouseMove>(evs[i])) { last_move = i; break; }
                const std::uint64_t id = s->spec.id;
                for (std::size_t i = 0; i < evs.size(); ++i) {
                    if (std::holds_alternative<MouseMove>(evs[i]) && i != last_move) continue;
                    // the program may close it from inside a handler: look it up again
                    auto it = std::ranges::find_if(children_, [&](const auto& c) { return c->spec.id == id; });
                    if (it == children_.end()) break;
                    child_event(cx, **it, evs[i]);
                }
            }
        }
    }

    template <class Cx>
    void child_event(Cx& cx, Surface& s, const Event& ev) {
        if (const auto* r = std::get_if<ResizeEvent>(&ev)) { s.size = r->size; s.dpi = r->dpi_scale; s.dirty = true; }
        if (std::holds_alternative<FrameEvent>(ev)) return;
        const std::uint64_t id = s.spec.id;
        const auto wrap = [&](const Event& e) { (void)emit(cx, WindowEvent{id, e}); };
        if (!event_position(ev)) { wrap(ev); dirty_ = s.dirty = true; return; }
        // pointer: the layer that took the press keeps it; overlays first
        const Node* layer = &s.tree;
        const bool held = s.input.pressed() != 0 && s.press_layer.has_value();
        if (held && !std::holds_alternative<MouseDown>(ev)) {
            if (*s.press_layer != 0)
                for (const auto& o : s.overlays.items()) if (o.id == *s.press_layer) { layer = &o.content; break; }
        } else {
            if (std::holds_alternative<MouseDown>(ev)) s.press_layer = 0;
            const auto pos = *event_position(ev);
            if (const Overlay* over = s.overlays.empty() ? nullptr : s.overlays.hit(pos)) {
                layer = &over->content;
                if (std::holds_alternative<MouseDown>(ev)) s.press_layer = over->id;
            } else if (std::holds_alternative<MouseDown>(ev) && !s.overlays.empty()) {
                auto gone = s.overlays.dismissed_by(pos);
                if (!gone.empty()) {
                    bool eaten = false;
                    for (std::uint64_t oid : gone) eaten = eaten || s.overlays.eats_press(oid);
                    for (std::uint64_t oid : gone) (void)emit(cx, Left{oid});
                    s.dirty = dirty_ = true;
                    if (eaten) return;   // a click-through popup closed: the press lands too
                }
                if (s.overlays.captures_input()) return;
            }
        }
        const auto h0 = s.input.hovered(), p0 = s.input.pressed(), f0 = s.input.focused();
        const auto gestures = s.input.handle(ev, *layer, s.win.now());
        if (!gestures.empty() || s.input.hovered() != h0 || s.input.pressed() != p0 || s.input.focused() != f0)
            s.dirty = dirty_ = true;
        wrap(ev);
        emit_gestures(cx, gestures, &s.tree, &s.overlays);
        if (std::holds_alternative<MouseUp>(ev)) s.press_layer.reset();
        // the pointer's shape over this window
        const CursorShape want = [&] {
            if (const Overlay* o = s.overlays.empty() ? nullptr : s.overlays.hit(s.input.cursor())) return cursor_at(o->content, s.input.cursor());
            return cursor_at(s.tree, s.input.cursor());
        }();
        if (want != s.cursor) { s.cursor = want; show_cursor(s.win, want); }
    }

    /// Draw every child window that changed (or animates).
    void draw_children(const typename P::Model& model, double dt) {
        if constexpr (has_children) {
            for (auto& sp : children_) {
                Surface& s = *sp;
                if (!s.dirty && !s.moving && !dirty_children_) continue;
                s.dirty = false;
                s.size = s.win.size();
                s.dpi = s.win.dpi_scale();
                s.overlays.clear();
                s.tracked.clear();
                Ctx ctx{s.size, s.dpi, time_, theme_, &latency_, {}, &bindings_->measurer, &s.tracked, &s.overlays, &s.input};
                try {
                    detail::ctx_scope scope{ctx};
                    s.tree = P::window_view(model, s.spec.id);
                } catch (...) {
                    continue;
                }
                const auto& measurer = bindings_->measurer;
                CascadeInput ci{};
                ci.theme = &theme_;
                ci.viewport = s.size;
                ci.hovered = s.input.hovered();
                ci.pressed = s.input.pressed();
                ci.press_inside = s.input.press_inside();
                ci.focused = s.input.focused();
                ci.focus_visible = s.input.focus_visible();
                ci.previous_ids = s.seen_valid ? &s.seen : nullptr;
                CascadeResult cr = cascade(s.tree, ci);
                for (auto& o : s.overlays.items()) {
                    const CascadeResult r = cascade(o.content, ci);
                    cr.transitions = cr.transitions || r.transitions;
                }
                s.seen.clear();
                collect_starting_ids(s.tree, s.seen);
                for (const auto& o : s.overlays.items()) collect_starting_ids(o.content, s.seen);
                s.seen_valid = true;
                layout::layout_tree(s.tree, s.size, measurer);
                s.tracked.observe_all(s.tree);
                std::vector<const Node*> placed;
                auto& items = s.overlays.items();
                std::stable_sort(items.begin(), items.end(), [](const Overlay& a, const Overlay& b) { return a.layer < b.layer; });
                for (auto& o : items) {
                    const Node* a = o.anchor_id != 0 ? s.tree.find(o.anchor_id) : nullptr;
                    for (std::size_t k = 0; a == nullptr && o.anchor_id != 0 && k < placed.size(); ++k) a = placed[k]->find(o.anchor_id);
                    const Rect anchor = o.anchor_rect ? *o.anchor_rect : o.anchor_id != 0 ? (a ? a->frame() : Rect{}) : Rect{Vec2{}, s.size};
                    const Vec2 natural = layout::measure(o.content, layout::Constraints{s.size.x, s.size.y}, measurer);
                    const Node* w = o.within_id != 0 ? s.tree.find(o.within_id) : nullptr;
                    Rect placed_r = w ? overlay::resolve_within(o.placement, anchor, natural, w->frame(), o.offset, o.at.value_or(s.input.cursor()), o.may_cover_anchor, o.edge)
                                      : overlay::resolve(o.placement, anchor, natural, s.size, o.offset, o.at.value_or(s.input.cursor()), o.may_cover_anchor, o.edge);
                    placed_r.origin = placed_r.origin + o.shift;
                    layout::arrange(o.content, placed_r, measurer);
                    placed.push_back(&o.content);
                }
                s.motion.begin_frame();
                if (cr.transitions || s.motion.size() > 0) {
                    const double mdt = std::exchange(s.motion_dt, 0.0) + dt;
                    s.motion.visit_root(s.tree, mdt);
                    std::uint64_t salt = 0;
                    for (auto& o : items) s.motion.visit_root(o.content, mdt, o.id != 0 ? o.id : ++salt);
                }
                s.motion.end_frame();
                if (s.tracked.animating()) s.tracked.step_all(dt);
                s.moving = s.motion.animating() || s.tracked.animating();
                // re-resolve hover against the new layout (a menu closed, a list scrolled)
                {
                    const Overlay* over = s.overlays.empty() ? nullptr : s.overlays.hit(s.input.cursor());
                    (void)s.input.rehover(over ? over->content : s.tree);
                }
                const auto paint_all = [&] {
                    s.draws.clear();
                    render::PaintOptions po{};
                    po.dpi_scale = s.dpi;
                    po.measurer = &measurer;
                    po.glyphs = &bindings_->glyphs;
                    po.clear_color = theme_.background;
                    render::paint(s.tree, s.draws, po);
                    for (const auto& o : items) {
                        if (o.scrim > 0.0f) s.draws.fill_rect(Rect{Vec2{}, s.size * s.dpi}, colors::black.fade(o.scrim));
                        render::paint(o.content, s.draws, po);
                    }
                };
                paint_all();
                if (cfg_.fonts->atlas_moved()) paint_all();
                present_child(s);
            }
            dirty_children_ = false;
        }
    }

    /// One shared glyph atlas, one texture per GPU window: each window
    /// presents with exactly the regions it has not uploaded yet.
    void present_child(Surface& s) {
        auto& a = cfg_.fonts->atlas();
        const Rect own = a.dirty_region(), own_c = a.color_dirty_region();
        if (a.generation() != s.atlas_gen) {
            s.atlas_gen = a.generation();
            s.atlas_owed = s.color_owed = Rect{0, 0, static_cast<float>(a.width()), static_cast<float>(a.height())};
        }
        a.mark_dirty(s.atlas_owed);
        a.mark_color_dirty(s.color_owed);
        s.win.present(s.draws, theme_.background);
        s.atlas_owed = s.color_owed = Rect{};
        // what the main window has not uploaded yet stays owed to it
        a.clear_dirty();
        a.clear_color_dirty();
        a.mark_dirty(own);
        a.mark_color_dirty(own_c);
    }

    /// After the main window presented: whatever it uploaded is owed to every child.
    void note_main_uploads(const Rect& cov, const Rect& col) {
        for (auto& s : children_) {
            if (!cov.empty()) s->atlas_owed = s->atlas_owed.empty() ? cov : s->atlas_owed.unite(cov);
            if (!col.empty()) s->color_owed = s->color_owed.empty() ? col : s->color_owed.unite(col);
        }
    }

    std::vector<std::unique_ptr<Surface>> children_;
    /// images uploaded with upload(): every window gets them
    std::vector<std::pair<std::uint32_t, std::shared_ptr<const ImageData>>> images_;
    bool dirty_children_ = false;   ///< redraw every child (the model changed)
    double child_time_ = 0.0;

  public:

    // ── introspection (tests, examples) ─────────────────────────────────

    [[nodiscard]] W& window() noexcept { return window_; }
    [[nodiscard]] const Interaction& input() const noexcept { return input_; }
    [[nodiscard]] const Node& tree() const noexcept { return tree_; }
    /// This frame's overlays (menus, modals, toasts), as posted.
    [[nodiscard]] const OverlayList& overlay_list() const noexcept { return overlays_; }
    /// Read time from `c` (the kernel's clock) instead of a default one.
    void set_clock(const Clock& c) noexcept { clock_ = &c; }
    [[nodiscard]] typename Clock::time_point now_() const noexcept {
        return clock_ != nullptr ? clock_->now() : own_clock_.now();
    }
    /// A `transition(...)` spring is still moving (the host is drawing for it).
    [[nodiscard]] bool transitioning() const noexcept { return motion_.animating() || morphing_; }
    /// A theme morph is running (see AppConfig::theme_morph).
    [[nodiscard]] bool morphing() const noexcept { return morphing_; }
    /// The theme the last frame was drawn in (mid-morph: the blend).
    [[nodiscard]] const Theme& theme() const noexcept { return theme_; }
    [[nodiscard]] const LatencyStats& latency() const noexcept { return latency_; }
    /// memo() on or off (MAYAG_MEMO=0 at startup). Off, every frame is built
    /// from scratch: a test draws a scene both ways and compares the pixels,
    /// so a memo key that misses an input shows up as a mismatch.
    void set_memo(bool on) noexcept { memo_on_ = on; dirty_ = true; }
    /// memo() hits and misses since startup (or the last report).
    [[nodiscard]] const MemoCache::Stats& memo_stats() const noexcept { return memos_.stats; }
    /// Paint-cache replays and recordings since startup (or the last report).
    [[nodiscard]] const render::PaintCache::Stats& paint_cache_stats() const noexcept { return paint_cache_.stats; }
    [[nodiscard]] bool busy_loop_detected() const noexcept { return busy_warned_; }
    /// A scroll view's measurement never settled and its redraws were stopped.
    [[nodiscard]] bool layout_oscillation_detected() const noexcept { return geometry_warned_; }
    [[nodiscard]] std::string_view renderer_name() const noexcept { return window_.renderer_name(); }
    [[nodiscard]] bool frames_on() const noexcept { return frames_on_; }

    /// Is `p` on the node an overlay is anchored to (its trigger)?
    [[nodiscard]] bool on_anchor(const Overlay& o, Vec2 p) const {
        if (o.anchor_id == 0) return false;
        const Node* a = tree_.find(o.anchor_id);
        for (std::size_t k = 0; a == nullptr && k < overlays_.items().size(); ++k)
            if (&overlays_.items()[k] != &o) a = overlays_.items()[k].content.find(o.anchor_id);
        return a != nullptr && a->frame().contains(p);
    }

    [[nodiscard]] std::optional<Rect> node_rect(std::uint64_t id) const {
        // Overlays first, topmost layer first: a node in an open menu is what
        // a click at its centre reaches, so that is the rect a test wants.
        const Overlay* best = nullptr;
        const Node* hit = nullptr;
        for (const auto& o : overlays_.items()) {
            if (const Node* n = o.content.find(id); n && (best == nullptr || o.layer >= best->layer)) {
                best = &o;
                hit = n;
            }
        }
        if (hit != nullptr) return hit->frame();
        if (const Node* n = tree_.find(id)) return n->frame();
        return std::nullopt;
    }
    [[nodiscard]] std::optional<Rect> node_rect(std::string_view name) const {
        return node_rect(dsl::node_id(name));
    }
    [[nodiscard]] Vec2 center_of(std::string_view name) const {
        if (auto r = node_rect(name)) return r->center();
        return Vec2{-1.0f, -1.0f};
    }
    [[nodiscard]] Vec2 center_of(std::uint64_t id) const {
        if (auto r = node_rect(id)) return r->center();
        return Vec2{-1.0f, -1.0f};
    }

    /// Fire the frame clock now with this dt (headless driver: 1/60 per tick).
    template <class K>
    void tick_frame(K& k, double dt) {
        flush_handled(k);
        if (frames_on_ && frame_make_) k.dispatch(frame_make_(dt));
        time_ += dt;
        if (tracked_.animating()) { tracked_.step_all(dt); dirty_ = true; }
        if (motion_.animating()) dirty_ = true;
        motion_dt_ += dt;
        morph_dt_ += dt;
        if (morphing_) dirty_ = true;
    }

    // ── driven from a foreign loop (Cocoa) ───────────────────────────────

    /// The loop pushes window input and owns frame timing (a display link),
    /// so the host neither polls the window nor paces frames itself.
    void set_external_loop(bool on) noexcept { external_loop_ = on; }

    /// Does anything want display refreshes right now? The loop runs its
    /// display link exactly while this is true.
    [[nodiscard]] bool wants_frames() const noexcept { return animating(); }
    /// The view-clock time (seconds) the last frame booked its next change at
    /// (request_frame_at / stepper), or < 0: nothing booked. What a timed
    /// visual's test asserts on, independent of whatever else animates.
    [[nodiscard]] double next_change_at() const noexcept { return change_at_; }
    /// The overlays the last frame posted (menus, modals, toasts), for tests
    /// that look at what a modal drew.
    [[nodiscard]] const OverlayList& overlays() const noexcept { return overlays_; }

    /// Why frames are wanted, the first reason that holds ("" when none):
    /// "on_frame" (the program's subscription), "request" (a view asked:
    /// request_animation_frame, a starting() look, scroll geometry), "tracked",
    /// "transition" (a style spring), "morph" (a theme change), "child".
    /// For tools that hunt frames nothing visible needed.
    [[nodiscard]] const char* frame_reason() const noexcept {
        if (frames_on_) return "on_frame";
        if (motion_pending_) return "request";
        if (tracked_.animating()) return "tracked";
        if (motion_.animating()) return "transition";
        if (morphing_) return "morph";
        if (children_animating()) return "child";
        return "";
    }

    /// One display refresh. `dt` is the time since the previous one.
    template <class K>
    void vsync(K& k, double dt) {
        if (!animating()) return;
        dt = std::min(std::max(dt, 0.0), 0.1);
        time_ = std::chrono::duration<double>(now_() - start_).count();
        if (tracked_.animating()) tracked_.step_all(dt);
        if (frames_on_ && frame_make_) k.dispatch(frame_make_(dt));
        motion_dt_ += dt;
        morph_dt_ += dt;
        if (morphing_) dirty_ = true;
        dirty_ = true;          // springs and widget motion redraw even without a tick
        tick_pending_ = true;   // a display-link frame draws at once, unpaced
    }

  private:
    /// The dt of a frame that is due now, advancing the frame clock; nullopt
    /// when nothing is animating or the next frame isn't due yet.
    std::optional<double> take_frame() {
        if (external_loop_) return std::nullopt;   // vsync() does this
        const auto now = now_();
        if (!animating() || now < next_frame_) return std::nullopt;
        // Animate to DISPLAY time (pacing rule 2): the vblank this frame is
        // shown at, not the wake-up instant; the refresh is the one the tick
        // was booked for (rule 6), and motion resuming after an idle steps a
        // single refresh (rule 3).
        const auto g = grid();
        const auto target = g.tick_target(now, booked_tick_);
        const auto step = pacing::tick_step(last_tick_, target, period_);
        const double dt = step.dt;
        if (step.counted) {
            ++ticks_;
            if (step.skipped) ++janks_;   // a refresh shown twice: visible judder
            static const bool say = [] { const char* e = std::getenv("MAYAG_PRESENTSTATS"); return e && *e && *e != '0'; }();
            if (say && ticks_ % 120 == 0) {
                ::mayag::diag::say("mayag: judder %llu of %llu animation frames skipped a refresh\n",
                             static_cast<unsigned long long>(janks_), static_cast<unsigned long long>(ticks_));
                if constexpr (platform::has<W, platform::cap::counts_latch_misses>) {
                    const auto [missed, tried] = window_.latch_misses();
                    ::mayag::diag::say("mayag: latch margin %.2f ms, %llu of %llu frames missed their refresh\n", static_cast<double>(window_.latch_margin().count()) / 1e6,
                                 static_cast<unsigned long long>(missed), static_cast<unsigned long long>(tried));
                }
            }
        }
        last_tick_ = target;
        booked_tick_ = g.next_tick_target(now, target);
        next_frame_ = g.wake_for(*booked_tick_);
        return dt;
    }

    /// When a frame drawn now will reach the glass: the vblank ending the
    /// refresh whose late-latch point it makes (the next one's, past it).
    /// Monotonic, on the display's own grid (the compositor clock anchors
    /// it), so frame-to-frame steps are whole refreshes.
    [[nodiscard]] time_point display_time(time_point now) const noexcept {
        if (!cfg_.vsync) return now;   // shown at once: real time is display time
        return grid().display_time(now);   // pacing rule 2
    }

  public:

    /// Draw the model. `fault` reports a throwing view to the kernel.
    template <class OnFault>
    void draw(const typename P::Model& model, OnFault&& fault) {
        resized_ = false;
        draw_impl(model, std::forward<OnFault>(fault));
    }

  private:
    static constexpr std::uint64_t kWindow = 1;
    static constexpr std::uint64_t kClock = 2;

    // ── the compositor's clock ──────────────────────────────────────────────
    // Every frame slot, late-latch point and animation tick is laid on the
    // vblank grid. Guessed, that grid drifts (60.006 Hz is not 60) and goes
    // stale, and a draw aimed just before a deadline lands just after it: a
    // whole refresh of lag with no slow code anywhere. So the grid is the
    // compositor's: each tick re-anchors vblank_ and period_ to the frame DWM
    // just began. Armed only while frames are wanted (or one is owed), and
    // boosted to the display's higher rate while the motion is the user's.
    std::optional<jaal::platform::display_clock> dclock_;
    std::optional<jaal::platform::native_reactor::registration> clock_reg_;
    std::uint64_t clock_seq_ = 0;
    void take_clock() {
        if (!dclock_) return;
        const auto f = dclock_->tick();
        if (f.seq == clock_seq_ || f.at == decltype(f.at){}) return;
        clock_seq_ = f.seq;
        if constexpr (std::same_as<time_point, std::chrono::steady_clock::time_point>) {
            const auto drawn_at = drawn_slot_ >= 0 ? slot_start(drawn_slot_) : time_point{};
            vblank_ = f.at;
            if (f.period.count() > 0) period_ = std::chrono::duration_cast<duration_t>(f.period);
            if (drawn_slot_ >= 0) drawn_slot_ = slot_of(drawn_at + period_ / 2);
        }
    }
    void pace_clock() noexcept {
        if (!dclock_) return;
        const bool want = animating() || (!away_ && (dirty_ || draw_owed_));
        dclock_->arm(want);
        dclock_->boost(want && input_since_render_ && animating());
    }
    static constexpr std::chrono::nanoseconds kPollPeriod{8'000'000}, kPollAway{100'000'000};
    [[nodiscard]] std::chrono::nanoseconds poll_period() const noexcept { return away_ ? kPollAway : kPollPeriod; }
    /// A flood's rasterising budget per frame, ms (SetBacklog; FontStack::set_raster_budget).
    static constexpr double kFloodRasterMs = 4.0;

    // For fd-less windows: pump through the context attach() captured.
    struct erased_cx {
        window_host& h;
        std::size_t emit(const window_events& e) { return h.cx_(e); }
        void stop(int code) { h.stop_(code); }
    };
    void pump_erased() {
        erased_cx cx{*this};
        pump(cx);
    }

    /// Tell the platform whether a text field has keyboard focus, and where
    /// its caret is: that enables the input method (fcitx5/ibus on Wayland)
    /// and puts its candidate window at the caret. A node counts as text
    /// entry by role (`text_field`, set by text_field / code_view /
    /// terminal_view, or by `| role(...)` on a custom one). With none
    /// focused, the node that `takes_typing` is it, if the view has one.
    void sync_text_input() {
        if constexpr (platform::has<W, platform::cap::takes_text_input>) {
            const std::uint64_t f = input_.focused();
            const Node* n = f != 0 ? tree_.find(f) : nullptr;
            if (n == nullptr && f != 0) {
                for (const auto& o : overlays_.items())
                    if (const Node* m = o.content.find(f)) { n = m; break; }
            }
            if (n == nullptr || n->style().a11y_role != a11y::Role::text_field) n = typed_into(tree_);
            const bool entry = n != nullptr;
            Rect caret{};
            if (entry) {
                const Rect fr = n->frame();   // logical px, like the protocol
                const Rect& c = n->style().caret_rect;
                caret = c.size.y > 0.0f
                    ? Rect{Vec2{fr.origin.x + c.origin.x, fr.origin.y + c.origin.y}, c.size}
                    : Rect{fr.origin, Vec2{1.0f, fr.size.y}};
            }
            window_.set_text_input(entry, caret);
        }
    }

    [[nodiscard]] static const Node* typed_into(const Node& n) noexcept {
        if (n.style().takes_typing) return &n;
        for (const auto& c : n.children())
            if (const Node* at = typed_into(c)) return at;
        return nullptr;
    }

    /// The view asked to be drawn again at change_at_ (seconds since start).
    [[nodiscard]] time_point change_point() const noexcept {
        return start_ + std::chrono::duration_cast<duration_t>(std::chrono::duration<double>(change_at_));
    }
    [[nodiscard]] bool change_due(time_point now) const noexcept { return change_at_ >= 0.0 && now >= change_point(); }

    [[nodiscard]] bool animating() const noexcept {
        return !away_ && (frames_on_ || motion_pending_ || tracked_.animating() || motion_.animating() || morphing_ || children_animating());
    }

    /// Can nobody see this program, its child windows included?
    [[nodiscard]] bool unseen() const noexcept {
        if constexpr (platform::has<W, platform::cap::knows_sight>)
            return window_.out_of_sight() && std::ranges::all_of(children_, [](const auto& s) { return s->win.out_of_sight(); });
        else return false;
    }
    /// Look whether that changed; true when it did.
    bool look() noexcept {
        if (unseen() == away_) return false;
        away_ = !away_;
        if (!away_) dirty_ = true;
        pace_clock();
        return true;
    }

    // ── input → gestures ────────────────────────────────────────────────

    template <class Cx>
    void handle_event(Cx& cx, const Event& ev_in) {
        // A press names the control under it (MouseDown::control), found on
        // the layer that will take it: the topmost overlay there, else the
        // main tree. The program reads it instead of remembering rects.
        Event stamped;
        const Event* evp = &ev_in;
        if (const auto* md = std::get_if<MouseDown>(&ev_in); md && (md->control == 0 || md->click_count <= 0)) {
            MouseDown d = *md;
            const Node* layer = &tree_;
            if (const Overlay* over = overlays_.hit(d.position)) layer = &over->content;
            if (d.control == 0) d.control = Interaction::identify_control(*layer, d.position);
            // the count the gestures will give this press, on the event too:
            // on(MouseDown) reads it (a terminal's word / line select)
            if (d.click_count <= 0) d.click_count = input_.count_for(d, *layer, window_.now());
            stamped = d;
            evp = &stamped;
        }
        const Event& ev = *evp;
        const bool from_user = !std::holds_alternative<ResizeEvent>(ev) &&
                               !std::holds_alternative<FocusEvent>(ev) &&
                               !std::holds_alternative<SightEvent>(ev) &&
                               !std::holds_alternative<CloseRequest>(ev) &&
                               !std::holds_alternative<FrameEvent>(ev);
        if (from_user) input_since_render_ = true;

        if (const auto* r = std::get_if<ResizeEvent>(&ev)) {
            size_ = r->size;
            dpi_  = r->dpi_scale;
            safe_ = r->safe;
            dirty_ = resized_ = true;
            geometry_streak_ = 0;   // a new size moves the measurements by itself
        }
        if (std::holds_alternative<FrameEvent>(ev)) return;   // the host owns the clock now
        if (std::holds_alternative<MouseDown>(ev) || std::holds_alternative<KeyEvent>(ev) ||
            std::holds_alternative<ScrollEvent>(ev) || std::holds_alternative<TextEvent>(ev))
            block_tooltip();

        // The close button. A program that doesn't handle it still closes.
        if (std::holds_alternative<CloseRequest>(ev)) {
            if (emit(cx, CloseRequest{}) == 0) cx.stop(0);
            return;
        }

        // Tab moves focus; Enter/Space on the focused node is a click --
        // EXCEPT in a text-entry node (a terminal, a code editor, a field:
        // role text_field), which owns those keys the way a browser input
        // owns Tab-in-a-textarea. A terminal that loses Tab to focus
        // traversal cannot complete a path; one that turns Enter into a
        // click cannot run a command.
        if (const auto* k = std::get_if<KeyEvent>(&ev)) {
            const Node* fnode = node_by_id(input_.focused());
            // a page that owns the keyboard (owns_keys) keeps Tab and Enter
            // while focus is inside it, or nowhere and the page is shown
            const auto owned = [&] {
                std::uint64_t f = input_.focused();
                if (f != 0 && fnode == nullptr) f = 0;   // focus on something no longer shown: nowhere
                const auto walk = [&](const auto& self, const Node& n, bool in) -> int {   // 1 owned, 0 found unowned, -1 not here
                    const bool here = in || n.style().owns_keys;
                    if (f == 0 ? here : n.style().id == f) return here ? 1 : 0;   // focus nowhere: any owner shown
                    for (const auto& kid : n.children())
                        if (const int r = self(self, kid, here); r >= 0) return r;
                    return -1;
                };
                return walk(walk, tree_, false) == 1;
            };
            const bool text_entry = (fnode != nullptr && fnode->style().a11y_role == a11y::Role::text_field)
                                 || ((k->key == Key::tab || k->key == Key::enter || k->key == Key::space) && owned());
            if (k->key == Key::tab && !k->mods.ctrl && !k->mods.super && !text_entry) {
                input_.focus_next(focus_scope(), k->mods.shift, cfg_.keyboard_navigation);
                reveal_focus();
                dirty_ = true;
            }
            // (what has focus but lies under a sheet that has since opened is
            // not pressed: Enter is then the sheet's)
            if ((k->key == Key::enter || k->key == Key::space) &&
                input_.focused() != 0 && k->mods.none() && !text_entry &&
                (!cfg_.keyboard_navigation || focus_scope().find(input_.focused()) != nullptr)) {
                // An inline on_click on the focused node answers first: an
                // element that says what a click does needs no on(Activated).
                const auto before = handled_.size();
                collect_handlers(Gesture{Gesture::Kind::activate, input_.focused()});
                if (handled_.size() > before) {
                    (void)emit(cx, Activated{input_.focused()});
                    dirty_ = true;
                    return;
                }
                // Consumed only when the program handled it; otherwise the
                // key falls through to its own Space/Enter binding.
                if (emit(cx, Activated{input_.focused()}) > 0) {
                    dirty_ = true;
                    return;
                }
            }
        }

        // Overlays see pointer input first: a modal swallows what's behind
        // it, and a click outside a menu dismisses the menu.
        //
        // POINTER CAPTURE spans layers: while a button is held, every move
        // and the release go to the layer that took the press -- a scrollbar
        // dragged across a toast, a slider dragged off a dialog's edge, must
        // keep dragging.
        const bool held = input_.pressed() != 0 && press_layer_.has_value();
        if (held && event_position(ev) && !std::holds_alternative<MouseDown>(ev)) {
            const Node* layer = &tree_;
            if (*press_layer_ != 0)
                for (const auto& o : overlays_.items()) if (o.id == *press_layer_) { layer = &o.content; break; }
            const auto gestures = input_.handle(ev, *layer, window_.now());
            if (!gestures.empty()) dirty_ = true;
            (void)emit(cx, ev);
            emit_gestures(cx, gestures);
            update_cursor();
            if (std::holds_alternative<MouseUp>(ev)) press_layer_.reset();
            return;
        }
        if (std::holds_alternative<MouseDown>(ev)) press_layer_ = 0;   // the main tree, unless an overlay takes it
        if (!overlays_.empty()) {
            if (const auto pos = event_position(ev)) {
                const bool is_press = std::holds_alternative<MouseDown>(ev);
                if (const Overlay* over = overlays_.hit(*pos)) {
                    if (is_press) {
                        // A press inside a lower overlay (a modal panel) still closes
                        // the menus stacked above it -- then the press goes through,
                        // so the click lands on what it was aimed at (one click, not two).
                        bool closed = false;
                        for (const auto& o : overlays_.items())
                            if (o.layer > over->layer && closes_outside(o.dismiss) &&
                                !o.content.frame().contains(*pos) && !on_anchor(o, *pos)) {
                                (void)emit(cx, Left{o.id});
                                closed = true;
                            }
                        if (closed) dirty_ = true;
                        press_layer_ = over->id;
                    }
                    const auto gestures = input_.handle(ev, over->content, window_.now());
                    if (!gestures.empty()) dirty_ = true;
                    (void)emit(cx, ev);
                    emit_gestures(cx, gestures);
                    update_cursor();
                    return;
                }
                if (is_press) {
                    auto gone = overlays_.dismissed_by(*pos);
                    // a press on a menu's own trigger is the trigger's (it toggles), not "outside"
                    bool on_trigger = false;
                    std::erase_if(gone, [&](std::uint64_t oid) {
                        for (const auto& o : overlays_.items())
                            if (o.id == oid && on_anchor(o, *pos)) { on_trigger = true; return true; }
                        return false;
                    });
                    if (!gone.empty()) {
                        bool eaten = false;
                        for (std::uint64_t id : gone) eaten = eaten || overlays_.eats_press(id);
                        for (std::uint64_t id : gone) (void)emit(cx, Left{id});
                        dirty_ = true;
                        // a click-through popup (Dismiss::on_click_through) closed: the
                        // press goes on to what it was aimed at
                        if (eaten) return;
                    }
                    // ...so it reaches the trigger, even though that menu captures
                    // every other press (a select in a page, not inside a modal)
                    if (overlays_.captures_input() && !on_trigger) return;
                }
                if (std::holds_alternative<MouseMove>(ev)) update_cursor();
            }
        }


        // Repaint only when hover/press/focus changed: that is all a view can
        // see of the pointer through Ctx.
        const auto before_hover   = input_.hovered();
        const auto before_pressed = input_.pressed();
        const auto before_focus   = input_.focused();
        const bool before_vis     = input_.focus_visible();
        const bool before_inside  = input_.press_inside();
        const auto gestures = input_.handle(ev, tree_, window_.now());
        if constexpr (requires { window_.end_glide(); }) if (input_.take_glide_spent()) window_.end_glide();
        if (input_.hovered() != before_hover || input_.pressed() != before_pressed ||
            input_.focused() != before_focus || input_.focus_visible() != before_vis ||
            input_.press_inside() != before_inside) {
            dirty_ = true;
            if (input_.hovered() != before_hover) pace_trace("hover");
        }

        (void)emit(cx, ev);
        emit_gestures(cx, gestures);
        if (event_position(ev)) update_cursor();
    }

    // A raw window event, unpacked so the program's on(const KeyEvent&) etc.
    // sees the concrete type. FrameEvent isn't a window_event and is dropped.
    template <class Cx>
    std::size_t emit(Cx& cx, const Event& ev) {
        return std::visit([&](const auto& e) { return emit(cx, e); }, ev);
    }

    template <class Cx, class E>
    std::size_t emit(Cx& cx, const E& e) {
        if constexpr (std::is_constructible_v<window_events, E>) {
            const std::size_t n = cx.emit(window_events{e});
            emitted_ += n;
            return n;
        } else {
            return 0;
        }
    }

    template <class Cx>
    void emit_gestures(Cx& cx, const std::vector<Gesture>& gestures, const Node* root = nullptr,
                       const OverlayList* ovs = nullptr) {
        using K = Gesture::Kind;
        for (const auto& g : gestures) {
            collect_handlers(g, root, ovs);
            switch (g.kind) {
                case K::click:    (void)emit(cx, Clicked{g.node_id, g.local, g.click_count, g.button, g.mods}); break;
                case K::activate: (void)emit(cx, Activated{g.node_id}); break;
                case K::press:    (void)emit(cx, Pressed{g.node_id, g.local, g.button, g.click_count, g.mods}); break;
                case K::release:  (void)emit(cx, Released{g.node_id, g.local, g.button}); break;
                case K::enter:    (void)emit(cx, Entered{g.node_id}); break;
                case K::leave:    (void)emit(cx, Left{g.node_id}); break;
                case K::drag:     (void)emit(cx, Dragged{g.node_id, g.local, DragTravel{g.total}}); break;
                case K::scroll:   (void)emit(cx, Scrolled{g.node_id, g.local, g.delta, g.ended, g.velocity, g.momentum, g.at}); break;
            }
        }
    }

    // ── the keyboard's way around (AppConfig::keyboard_navigation) ─────

    /// Where Tab moves: the topmost overlay that takes input, else a subtree
    /// that claims it (`focus_scope`), else the whole tree.
    [[nodiscard]] const Node& focus_scope() const { return cfg_.keyboard_navigation ? front() : tree_; }
    /// ...what is in front, whoever asks: a screen reader reads that and nothing behind it.
    [[nodiscard]] const Node& front() const {
        const Overlay* top = nullptr;
        for (const auto& o : overlays_.items())
            if (!o.passthrough && o.dismiss != Dismiss::never && (top == nullptr || o.layer >= top->layer)) top = &o;
        if (top != nullptr) return top->content;
        const auto claimed = [](const auto& self, const Node& n) -> const Node* {
            if (n.style().focus_scope) return &n;
            for (const auto& k : n.children()) if (const Node* got = self(self, k)) return got;
            return nullptr;
        };
        const Node* scope = claimed(claimed, tree_);
        return scope != nullptr ? *scope : tree_;
    }

    /// The nodes from the scope's root down to the focused one; empty if it
    /// isn't in there.
    [[nodiscard]] std::vector<const Node*> focus_path() const {
        std::vector<const Node*> path;
        const std::uint64_t id = input_.focused();
        if (id == 0) return path;
        const auto walk = [&](const auto& self, const Node& n) -> bool {
            path.push_back(&n);
            if (n.style().id == id) return true;
            for (const auto& k : n.children()) if (self(self, k)) return true;
            path.pop_back();
            return false;
        };
        (void)walk(walk, focus_scope());
        return path;
    }

    /// Focus came by key to a control that is scrolled out of sight: scroll
    /// the nearest scroller around it so that it shows, with a little air. The
    /// scroller is asked the way a wheel asks it, so the program's own state
    /// moves and nothing here needs to know whose it is.
    void reveal_focus() {
        if (!cfg_.keyboard_navigation) return;
        const auto path = focus_path();
        if (path.size() < 2) return;
        const Rect f = path.back()->frame();
        for (std::size_t i = path.size() - 1; i-- > 0;) {
            const Node& around = *path[i];
            const ScrollState* s = around.style().layout.scroll;
            if (s == nullptr || around.style().id == 0) continue;
            const Rect v = around.frame();
            constexpr float air = 12.0f;
            float by = 0.0f;
            if (f.top() < v.top() + air) by = f.top() - v.top() - air;
            else if (f.bottom() > v.bottom() - air) by = num::min(f.bottom() - v.bottom() + air, f.top() - v.top() - air);
            by = num::clamp(by, -s->offset.y, num::max(0.0f, s->max_offset.y - s->offset.y));   // not past its ends
            if (by != 0.0f && s->speed > 0.0f)
                collect_handlers(Gesture{Gesture::Kind::scroll, around.style().id, v.center(), v.half(), Vec2{0.0f, -by / s->speed}});
            return;
        }
    }

    /// The theme's ring around the control that has focus by keyboard, when
    /// it shows focus in no way of its own. Over everything, clipped to what
    /// clips the control.
    void paint_focus_ring() {
        const auto path = focus_path();
        if (path.empty()) return;
        const Node& n = *path.back();
        if (n.cascade() != nullptr && (n.cascade()->uses & (state::bit::focus | state::bit::focus_visible)) != 0) return;
        Rect clip{Vec2{}, size_};
        for (std::size_t i = 0; i + 1 < path.size(); ++i)
            if (path[i]->style().clip || path[i]->style().layout.scroll != nullptr) clip = clip.intersect(path[i]->frame());
        constexpr float out = 2.0f;
        const Rect r = n.frame().expand(out);
        if (clip.empty() || !clip.intersects(r)) return;
        const Corners own = n.style().corners.clamp_to(n.frame().size);
        const auto grown = [&](float c) { return (c + out) * dpi_; };
        draws_.push_clip(clip.scale(dpi_));
        draws_.stroke_rect(r.scale(dpi_), num::max(1.0f, theme_.line_focus * dpi_), theme_.focus_ring,
                           Corners{grown(own.tl), grown(own.tr), grown(own.br), grown(own.bl)});
        draws_.pop_clip();
    }

    // ── inline handlers (`| on_click(Save{})`) ─────────────────────────

    /// The node a gesture landed on, in the main tree or an overlay.
    [[nodiscard]] const Node* node_by_id(std::uint64_t id) const {
        if (id == 0) return nullptr;
        if (const Node* n = tree_.find(id)) return n;
        for (const auto& o : overlays_.items())
            if (const Node* n = o.content.find(id)) return n;
        return nullptr;
    }

    /// Run the handlers on the gesture's node; their messages wait in
    /// handled_ until a kernel is at hand (flush_handled).
    void collect_handlers(const Gesture& g, const Node* root = nullptr, const OverlayList* ovs = nullptr) {
        using K = Gesture::Kind;
        const Node& in_tree = root != nullptr ? *root : tree_;
        const OverlayList& in_ovs = ovs != nullptr ? *ovs : overlays_;
        // BUBBLING, as in the DOM: a gesture runs the handlers of the node
        // it landed on, else of its nearest ancestor that handles that kind
        // of gesture. A widget can wrap a control and own its interaction
        // (an editor wrapping code_view, a panel wrapping a list) without
        // reaching into the control's children; the nearest handler wins,
        // so an inner control's own handler is never doubled by an outer one.
        // Enter/leave are about one node and do not bubble.
        std::vector<const Node*> path;
        const auto find_path = [&](const auto& self, const Node& n) -> bool {
            path.push_back(&n);
            if (n.style().id == g.node_id) return true;
            for (const auto& k : n.children()) if (self(self, k)) return true;
            path.pop_back();
            return false;
        };
        if (!find_path(find_path, in_tree)) {
            for (const auto& o : in_ovs.items()) {
                path.clear();
                if (find_path(find_path, o.content)) break;
            }
            if (path.empty() || path.back()->style().id != g.node_id) return;
        }
        const bool bubbles = g.kind != K::enter && g.kind != K::leave;
        const On on = [&] {
            switch (g.kind) {
                case K::click: case K::activate: return On::click;
                case K::press:   return On::press;
                case K::release: return On::release;
                case K::enter:   return On::enter;
                case K::leave:   return On::leave;
                case K::drag:    return On::drag;
                case K::scroll:  return On::scroll;
            }
            return On::click;
        }();
        for (auto it = path.rbegin(); it != path.rend(); ++it) {
            const Node& n = **it;
            const bool has = n.cascade() != nullptr &&
                std::ranges::any_of(n.cascade()->handlers, [&](const auto& h) { return h.on == on; });
            if (!has) { if (!bubbles) return; continue; }
            // `local` stays relative to the node the gesture HIT (the DOM's
            // offsetX): a bubbled scrollbar press still knows where on the
            // bar it landed. `node` names that target too.
            const Vec2 local = g.local;
            const auto run = [&](const auto& event) {
                for (const auto& h : n.cascade()->handlers)
                    if (h.on == on) {
                        HandlerResult r = h.call(h.fn, &event);
                        if (r.msg) handled_.push_back(std::move(r));
                    }
            };
            switch (g.kind) {
                case K::click:    run(Clicked{g.node_id, local, g.click_count, g.button, g.mods}); break;
                case K::activate: run(Clicked{g.node_id, {}, 1, MouseButton::left}); break;
                case K::press:    run(Pressed{g.node_id, local, g.button, g.click_count, g.mods}); break;
                case K::release:  run(Released{g.node_id, local, g.button}); break;
                case K::enter:    run(Entered{g.node_id}); break;
                case K::leave:    run(Left{g.node_id}); break;
                case K::drag:     run(Dragged{g.node_id, local, DragTravel{g.total}}); break;
                case K::scroll:   run(Scrolled{g.node_id, local, g.delta, g.ended, g.velocity, g.momentum, g.at}); break;
            }
            break;
        }
        if (!handled_.empty()) dirty_ = true;
    }

  public:
    /// Hand queued handler messages to the kernel, in gesture order. Called
    /// by every loop before it folds, so a click's message is folded on the
    /// same turn as the click.
    template <class K>
    void flush_handled(K& k) {
        if (handled_.empty()) return;
        auto batch = std::exchange(handled_, {});
        for (const auto& r : batch) {
            if (auto m = to_program_msg<typename P::Msg>(r)) {
                k.dispatch(std::move(*m));
            } else if (!handler_type_warned_) {
                handler_type_warned_ = true;
                ::mayag::diag::say("mayag: an on_click/on_* handler produced a message that is not one of the "
                                   "program's Msg alternatives; it was dropped.\n");
            }
        }
        dirty_ = true;
    }
    [[nodiscard]] bool has_handled() const noexcept { return !handled_.empty(); }

    /// Other clients pasting OUR text (the clipboard's, the primary
    /// selection's): the writes go to the clipboard lane -- a reader that
    /// stalls holds a worker, never the frame.
    void send_clipboard() {
        if constexpr (platform::has<W, platform::cap::pipes_clipboard>) {
            for (auto& s : window_.take_clipboard_sends()) {
                if (!clip_lane_) clip_lane_.emplace(1u);
                clip_lane_->post(+[](std::stop_token, int f, std::string t) { W::write_clipboard_fd(f, std::move(t)); }, s.fd,
                                 std::move(s.text));
            }
        }
    }
    /// Clipboard reads whose text is in: their messages, in the order the
    /// pastes were asked for (a later paste never overtakes an earlier one).
    template <class K>
    void take_pastes(K& k) {
        send_clipboard();
        while (!pastes_.empty() && pastes_.front().text.ready()) {
            Paste p = std::move(pastes_.front());
            pastes_.erase(pastes_.begin());
            std::string text;
            try { if (auto t = p.text.try_take()) text = std::move(*t); } catch (...) {}
            k.dispatch(p.make(std::move(text)));
            dirty_ = true;
        }
        while (!data_pastes_.empty() && data_pastes_.front().data.ready()) {
            DataPaste p = std::move(data_pastes_.front());
            data_pastes_.erase(data_pastes_.begin());
            std::vector<std::string> got;
            try { if (auto t = p.data.try_take()) got = std::move(*t); } catch (...) {}
            for (std::size_t i = 0; i < p.asked.size(); ++i)
                p.d.items.push_back(ClipItem{std::move(p.asked[i]), i < got.size() ? std::move(got[i]) : std::string{}});
            k.dispatch(p.make(std::move(p.d)));
            dirty_ = true;
        }
    }
    [[nodiscard]] bool paste_ready() const {
        return (!pastes_.empty() && pastes_.front().text.ready()) || (!data_pastes_.empty() && data_pastes_.front().data.ready());
    }
    /// Font families whose files are read: into the stack, in the order they
    /// were asked for, and their answers into the kernel -- before view(), so
    /// the frame that first draws a face is laid out with it.
    template <class K>
    bool take_fonts(K& k) {
        bool any = false;
        for (auto& d : std::exchange(fonts_done_, {})) {
            if (d.fallback) {
                if (d.seq != fallback_latest_[index_of(d.role)]) continue;
                k.dispatch(d.done(attach_fallbacks(d.role, fallbacks_loaded_[d.key])));
                any = true;
                continue;
            }
            if (d.seq != font_latest_[index_of(d.role)]) continue;   // a later ask for this role wins
            const auto& f = fonts_loaded_[d.key];
            attach_font(d.role, f);
            k.dispatch(d.done(f.name));
            any = true;
        }
        while (!font_jobs_.empty() && font_jobs_.front().loaded.ready()) {
            FontJob j = std::move(font_jobs_.front());
            font_jobs_.erase(font_jobs_.begin());
            if (j.fallback) {
                std::vector<typo::system::LoadedFamily> list;
                try { if (auto r = j.loaded.try_take()) list = std::move(r->list); } catch (...) {}
                auto& kept = fallbacks_loaded_[j.key] = std::move(list);
                if (j.seq != fallback_latest_[index_of(j.role)]) continue;
                k.dispatch(j.done(attach_fallbacks(j.role, kept)));
                dirty_ = true;
                any = true;
                continue;
            }
            typo::system::LoadedFamily f;
            try { if (auto r = j.loaded.try_take(); r && r->f) f = std::move(*r->f); } catch (...) {}
            auto& kept = fonts_loaded_[j.key] = std::move(f);
            // a later ask for this role (a menu browsed faster than faces
            // load): kept for later, not shown
            if (j.seq != font_latest_[index_of(j.role)]) continue;
            attach_font(j.role, kept);
            k.dispatch(j.done(kept.name));
            dirty_ = true;
            any = true;
        }
        return any;
    }
    [[nodiscard]] bool font_ready() const {
        return !fonts_done_.empty() || (!font_jobs_.empty() && font_jobs_.front().loaded.ready());
    }

  private:
    // ── tooltips ─────────────────────────────────────────────────────────
    //
    // Desktop behaviour, owned here so no widget needs a timer:
    //   * shown when the pointer has RESTED on a tooltipped node (or inside
    //     one) for `tip_delay`;
    //   * "warm": after one was shown, moving to the next tooltipped
    //     control shows its tooltip at once (scanning a toolbar), until the
    //     pointer has been on untipped ground for `tip_cooldown`;
    //   * hidden by a press, a key or a scroll, and stays hidden until the
    //     pointer moves to another control (it already did its job);
    //   * placed below the control (above when there is no room), never
    //     under the pointer, and transparent to input.
    static constexpr double tip_delay = 0.55, tip_cooldown = 0.6;
    /// The layer (overlay id, 0 = the main tree) holding the pointer while a
    /// button is down; see handle_event.
    std::optional<std::uint64_t> press_layer_;
    std::uint64_t tip_anchor_ = 0;
    double        tip_since_ = 0.0, tip_last_ = -10.0;
    bool          tip_shown_ = false, tip_blocked_ = false, tip_waiting_ = false;

    /// The nearest node on the path to `id` (inclusive) carrying a tooltip.
    /// The tree is searched for `id` alone, and a tooltip is asked of the
    /// nodes on the way back up from it: this runs every frame the pointer
    /// is over anything, and asking each node of the tree for its tooltip
    /// as well was a second cache line of every node's style. A memo subtree
    /// that came back as it was is known by its ids (MemoCache::Entry::ids):
    /// one that does not hold `id` is passed by -- a terminal's rows, each
    /// a handful of nodes with no id among them, were walked every frame.
    [[nodiscard]] static const Node* tooltip_owner(const Node& root, std::uint64_t id, const MemoCache* memos = nullptr) {
        const Node* best = nullptr;
        const auto walk = [&](const auto& self, const Node& n) -> bool {
            if (memos != nullptr && n.memo_reused())
                if (const auto* e = memos->find(n.memo_key()); e != nullptr && e->has_cascaded && !std::binary_search(e->ids.begin(), e->ids.end(), id))
                    return false;
            bool found = n.style().id == id;
            for (auto k = n.children().begin(); !found && k != n.children().end(); ++k) found = self(self, *k);
            if (found && best == nullptr && !n.style().tooltip.empty()) best = &n;
            return found;
        };
        (void)walk(walk, root);
        return best;
    }

    void block_tooltip() {
        if (tip_shown_) { tip_shown_ = false; tip_last_ = time_; dirty_ = true; }
        tip_blocked_ = true;
    }

    void post_tooltip() {
        using namespace dsl;
        tip_waiting_ = false;
        const std::uint64_t hov = input_.pressed() != 0 ? 0 : input_.hovered();
        const Node* owner = nullptr;
        if (hov != 0) {
            owner = tooltip_owner(tree_, hov, memo_on_ ? &memos_ : nullptr);
            if (owner == nullptr)
                for (const auto& o : overlays_.items())
                    if ((owner = tooltip_owner(o.content, hov)) != nullptr) break;
        }
        const std::uint64_t anchor = owner ? (owner->style().id != 0 ? owner->style().id : hov) : 0;
        if (anchor != tip_anchor_) {
            if (tip_shown_) tip_last_ = time_;
            tip_shown_ = false;
            tip_blocked_ = false;
            tip_anchor_ = anchor;
            tip_since_ = time_;
        }
        if (owner == nullptr || tip_blocked_) return;
        const bool warm = time_ - tip_last_ < tip_cooldown;
        if (!tip_shown_ && time_ - tip_since_ < (warm ? 0.0 : tip_delay)) { tip_waiting_ = true; return; }
        tip_shown_ = true;
        tip_last_ = time_;
        const Style& st = owner->style();
        Node body = ::mayag::detail::tooltip_card(theme_, st.tooltip, st.tooltip_keys, size_, bindings_->measurer);
        overlays_.add(Overlay{.content = std::move(body), .id = 0x7F00'0000'0000'0001ull, .anchor_id = anchor,
                              .placement = Placement::below_start, .dismiss = Dismiss::never, .offset = 6.0f,
                              .layer = 1000, .passthrough = true});
    }

    // ── the pointer's shape ──────────────────────────────────────────────
    //
    // CSS semantics, with the hit rules clicks use:
    //
    //   * the TOPMOST node under the pointer decides (back-to-front, like
    //     Interaction::identify), and its cursor is inherited from the
    //     nearest ancestor that set one (`arrow` means "inherit");
    //   * an unnamed node with no cursor of its own is transparent, exactly
    //     as it is to clicks -- a decorative layer painted over a button
    //     must not turn the button's hand back into an arrow;
    //   * a disabled control shows not_allowed;
    //   * while a press is held, the PRESSED node keeps its cursor (a split
    //     divider dragged past its 5px strip stays a resize arrow; a text
    //     selection dragged over a toolbar stays an I-beam), grab -> grabbing;
    //   * over an overlay, the overlay decides; behind a modal, it's an arrow;
    //   * resolved after every pointer event AND every frame, so a view that
    //     changes under a still pointer is reflected without a mouse move.

    /// Resolve within `n`: true when `n` claims the point; `out` then holds
    /// the cursor, `arrow` meaning "nobody on the path set one yet".
    static bool claim_cursor(const Node& n, Vec2 p, CursorShape& out) {
        if (!n.frame().contains(p)) return false;
        const Style& s = n.style();
        for (auto it = n.children().rbegin(); it != n.children().rend(); ++it) {
            if (claim_cursor(*it, p, out)) {
                if (out == CursorShape::arrow) out = own_cursor(s);
                return true;
            }
        }
        if (s.id == 0 && s.cursor == CursorShape::arrow) return false;   // transparent
        out = own_cursor(s);
        return true;
    }
    [[nodiscard]] static CursorShape own_cursor(const Style& s) noexcept {
        if (s.a11y_state.disabled && s.id != 0) return CursorShape::not_allowed;
        return s.cursor;
    }
    [[nodiscard]] static CursorShape cursor_at(const Node& n, Vec2 p) {
        CursorShape found = CursorShape::arrow;
        (void)claim_cursor(n, p, found);
        return found;
    }

    [[nodiscard]] CursorShape wanted_cursor() const {
        const Vec2 p = input_.cursor();
        if (const std::uint64_t held = input_.pressed(); held != 0) {
            if (const Node* n = node_by_id(held)) {
                const CursorShape c = own_cursor(n->style());
                if (c == CursorShape::grab) return CursorShape::grabbing;
                if (c != CursorShape::arrow && c != CursorShape::pointer) return c;
            }
        }
        if (!overlays_.empty()) {
            if (const Overlay* o = overlays_.hit(p)) return cursor_at(o->content, p);
            for (const auto& o : overlays_.items())
                if (o.dismiss == Dismiss::modal) return CursorShape::arrow;
        }
        return cursor_at(tree_, p);
    }

    void update_cursor() {
        const CursorShape want = wanted_cursor();
        if (want != current_cursor_) {
            current_cursor_ = want;
            show_cursor(window_, want);
        }
    }
    template <class Win>
    static void show_cursor(Win& w, CursorShape c) {
        if (c != CursorShape::none) w.set_cursor(c);
        else if constexpr (requires { w.hide_cursor(); }) w.hide_cursor();
        else w.set_cursor(CursorShape::arrow);
    }
  public:
    /// The pointer shape currently shown (for tests).
    [[nodiscard]] CursorShape current_cursor() const noexcept { return current_cursor_; }
  private:

    // ── the frame ───────────────────────────────────────────────────────

    /// Follow the program's theme, morphing between themes on a spring.
    /// Mid-morph the frame's theme is `lerp(from, to, x)`, and since view()
    /// runs every frame with it, EVERYTHING follows: widgets that read
    /// concrete theme values, layout (spacing and type reflow smoothly),
    /// tokens, sheets. At rest the theme is the target exactly (lerp's ends
    /// are exact), so a settled frame is pixel-identical to no morph at all.
    void advance_theme(const Theme& target, double dt) {
        if (!theme_seen_) {
            theme_ = theme_from_ = theme_to_ = target;
            theme_seen_ = true;
            return;
        }
        if (!(target == theme_to_)) {
            theme_from_ = theme_;            // from wherever the eye is now
            theme_to_   = target;
            if (cfg_.theme_morph && target.motion_scale > 0.0f) {
                morphing_ = true;
                morph_x_ = 0.0f;
                morph_v_ = 0.0f;
                dt = 1.0 / 120.0;            // feedback on the frame the change lands
            } else {
                morphing_ = false;
                theme_ = target;
                return;
            }
        }
        if (!morphing_) { theme_ = theme_to_; return; }
        // Critically damped, sped up by the theme's motion_scale.
        const float k = theme_to_.motion_scale;
        const float stiff = 170.0f * k * k, damp = 26.0f * k;
        float rem = num::clamp(static_cast<float>(dt), 0.0f, 0.25f);
        while (rem > 0.0f) {
            const float h = num::min(rem, 1.0f / 240.0f);
            rem -= h;
            morph_v_ += (stiff * (1.0f - morph_x_) - damp * morph_v_) * h;
            morph_x_ += morph_v_ * h;
        }
        if (num::abs(1.0f - morph_x_) < 1e-3f && num::abs(morph_v_) < 1e-2f) {
            morphing_ = false;
            morph_x_ = 1.0f;
            theme_ = theme_to_;
            return;
        }
        theme_ = lerp(theme_from_, theme_to_, morph_x_);
    }

    template <class OnFault>
    void draw_impl(const typename P::Model& model, OnFault&& fault) {
        dirty_ = false;
        size_ = window_.size();
        dpi_  = window_.dpi_scale();

        if (frame_counter_ == 0) startup::mark("first draw begins");
        // A flood (SetBacklog): rasterise at most a few ms of new glyphs a
        // frame; the rest come in the frames after (FontStack::set_raster_budget).
        cfg_.fonts->set_raster_budget(backlog_ && now_() < backlog_until_ ? kFloodRasterMs : frame_counter_ == 0 ? 0.0 : raster_budget_for(cfg_.raster_budget_ms, period_));
        const std::uint64_t deferred0 = cfg_.fonts->deferred();
        cfg_.fonts->begin_frame(frame_counter_++);
        FrameTiming frame{};
        frame.coalesced_moves = std::exchange(coalesced_moves_, 0);

        // A frame is built twice only when layout moved something the view
        // drew a follower from (a glued Tracked: the active tab's marker
        // under a window being resized) -- the second pass draws it where
        // its node IS. Everything here runs again as for a next frame, but
        // the ids "seen" before this frame: entry transitions start once
        // (each pass collects into seen_next_; the frame keeps the last).
        const double cpu0 = platform::thread_cpu_ms();
        const auto& measurer = bindings_->measurer;
        for (int pass = 0;; ++pass) {
        overlays_.clear();
        tracked_.clear();
        clear_animation_request();

        // The theme is application state when the program says so:
        // `static Theme theme(const Model&)`. Then a theme switch is an
        // ordinary update(); every var:: token, the Ctx theme and the window's
        // clear colour follow it on the same frame. Otherwise AppConfig's.
        advance_theme(theme_of<P>(model, cfg_.theme), std::exchange(morph_dt_, 0.0));
        // (a theme that sees through -- window_opacity below 1 -- turns the
        // window translucent where the platform can, at run time: the window
        // reads it from the clear's alpha at present, with set_backdrop)

        Ctx ctx{size_, dpi_, time_, theme_, &latency_, {}, &bindings_->measurer,
                &tracked_, &overlays_, &input_};
        ctx.safe = safe_;
        if constexpr (platform::has<W, platform::cap::measures_photons>) ctx.photon = window_.photon_stats();
        // Pull last frame's memo() subtrees out of the tree view() replaces.
        memos_.begin_frame(frame_counter_);
        ctx.memos = memo_on_ ? &memos_ : nullptr;
        interaction_reads_ = 0;
        ctx.interaction_reads = &interaction_reads_;
        {
            ScopedTimer t{frame.view_ms};
            try {
                tree_ = view_of<P>(model, ctx);
            } catch (...) {
                fault(std::current_exception());
                if (tree_.children().empty()) return;   // nothing good to show
            }
        }
        post_tooltip();

        {
            // The cascade: inheritance, state variants, tokens. Before layout,
            // because a variant may change padding or size.
            ScopedTimer t{frame.cascade_ms};
            CascadeInput ci{};
            ci.theme         = &theme_;
            ci.viewport      = size_;
            ci.hovered       = input_.hovered();
            ci.pressed       = input_.pressed();
            ci.press_inside  = input_.press_inside();
            ci.focused       = input_.focused();
            ci.focus_visible = input_.focus_visible();
            ci.previous_ids  = seen_ids_valid_ ? &seen_ids_ : nullptr;
            ci.memos         = memo_on_ ? &memos_ : nullptr;
            CascadeResult cr = cascade(tree_, ci);
            ci.memos = nullptr;   // overlays are rebuilt into a fresh list each frame
            for (auto& o : overlays_.items()) {
                const CascadeResult r = cascade(o.content, ci);
                cr.transitions = cr.transitions || r.transitions;
                cr.starting = cr.starting || r.starting;
            }
            const bool springs = cr.transitions;
            starting_pending_ = cr.starting;

            seen_next_.clear();
            collect_starting_ids(tree_, seen_next_, &memos_);
            for (const auto& o : overlays_.items()) collect_starting_ids(o.content, seen_next_);

            springs_ = springs;
        }
        { ScopedTimer t{frame.layout_ms}; layout::layout_tree(tree_, size_, measurer); }
        const bool relaid = tracked_.observe_all(tree_);
        if (relaid && pass == 0) continue;   // drawn a frame behind: once more, from where it is

        // Lay overlays out lowest layer first, so an overlay anchored INSIDE
        // another (a dropdown in a modal panel) finds its anchor already
        // placed. Anchors are looked up in the main tree, then in every
        // overlay arranged so far.
        std::vector<std::size_t> order(overlays_.items().size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return overlays_.items()[a].layer < overlays_.items()[b].layer;
        });
        std::vector<const Node*> placed_roots;
        for (std::size_t oi : order) {
            auto& o = overlays_.items()[oi];
            const Node* a = o.anchor_id != 0 ? tree_.find(o.anchor_id) : nullptr;
            for (std::size_t k = 0; a == nullptr && o.anchor_id != 0 && k < placed_roots.size(); ++k)
                a = placed_roots[k]->find(o.anchor_id);
            const Rect anchor = o.anchor_rect ? *o.anchor_rect : o.anchor_id != 0 ? (a ? a->frame() : Rect{}) : Rect{Vec2{}, size_};
            const Vec2 natural = layout::measure(o.content, layout::Constraints{size_.x, size_.y}, measurer);
            const Node* w = o.within_id != 0 ? tree_.find(o.within_id) : nullptr;
            Rect placed = w ? overlay::resolve_within(o.placement, anchor, natural, w->frame(), o.offset, o.at.value_or(input_.cursor()), o.may_cover_anchor, o.edge)
                            : overlay::resolve(o.placement, anchor, natural, size_,
                                               o.offset, o.at.value_or(input_.cursor()), o.may_cover_anchor, o.edge);
            placed.origin = placed.origin + o.shift;
            layout::arrange(o.content, placed, measurer);
            placed_roots.push_back(&o.content);
        }
        break;
        }   // the passes
        std::swap(seen_ids_, seen_next_);
        seen_ids_valid_ = true;

        // Transitions run AFTER layout. Everything they animate is paint-only
        // (colour, border, radii, shadows, opacity, transform), and layout has
        // already clamped radii to the real box: a pill that becomes a square
        // springs from its true radius (11 px), not from `radius_full`'s 1e9.
        motion_.begin_frame();
        motion_.set_memos(&memos_);
        motion_.set_pace(theme_.motion_scale);
        if (springs_ || motion_.size() > 0) {
            const double dt = std::exchange(motion_dt_, 0.0);
            motion_.visit_root(tree_, dt);
            std::uint64_t salt = 0;
            for (auto& o : overlays_.items()) motion_.visit_root(o.content, dt, o.id != 0 ? o.id : ++salt);
        } else {
            motion_dt_ = 0.0;
        }
        motion_.end_frame();

        if (cfg_.debug_bounds) {
            const auto issues = layout::audit(tree_, &measurer);
            if (issues.size() != last_issue_count_) {
                last_issue_count_ = issues.size();
                ::mayag::diag::say("%s", layout::format_issues(issues).c_str());
            }
        }

        draws_.clear();
        // Where the window draws a recording from the GPU's memory, a memo
        // subtree painted before stays out of the list (DrawList::Span).
        if constexpr (requires { window_.keeps_away(); }) draws_.keep_away(window_.keeps_away() && away_on_);
        {
            ScopedTimer t{frame.paint_ms};
            render::PaintOptions po{};
            po.dpi_scale    = dpi_;
            po.measurer     = &measurer;
            po.glyphs       = &bindings_->glyphs;
            po.debug_bounds = cfg_.debug_bounds;
            po.clear_color  = theme_.background.fade(theme_.window_opacity);
            // Reused memo subtrees replay last frame's instances (PaintCache):
            // a typed character repaints its row, not the screen.
            const auto atlas_epoch = [&] { return cfg_.fonts ? cfg_.fonts->atlas().layout_epoch() : 0; };
            // The frame before skipped glyphs for the budget: its recordings
            // miss them, so nothing it painted is replayed.
            const bool owed = std::exchange(glyphs_owed_, false);
            if (memo_on_ && !cfg_.debug_bounds) {
                paint_cache_.begin_frame(frame_counter_, owed ? ~0ull : atlas_epoch());
                paint_cache_.set_verify(verify_paint_);
                po.cache = &paint_cache_;
            }
            if constexpr (platform::has<W, platform::cap::speaks>)
                if (window_.listened_to()) window_.speak(a11y::spoken(front(), tree_.frame()));
            render::paint(tree_, draws_, po);
            // The atlas had to move glyphs mid-paint (it overflowed): uvs
            // recorded before the move are stale. Paint again, without the
            // cache (its recordings are stale too); the second pass finds
            // every glyph resident at its new place.
            if (cfg_.fonts && cfg_.fonts->atlas_moved()) {
                draws_.clear();
                po.cache = nullptr;
                paint_cache_.begin_frame(frame_counter_, ~0ull);   // forget them
                render::paint(tree_, draws_, po);
                (void)cfg_.fonts->atlas_moved();
            }
            paint_cache_.end_frame();
            memos_.end_frame();
            // Glyphs skipped for the flood's budget: owed, so draw again (the
            // budget resets each frame) until every one is in.
            if (cfg_.fonts->deferred() != deferred0) glyphs_owed_ = true;
            if (!overlays_.empty()) {
                auto sorted = overlays_.items();
                std::stable_sort(sorted.begin(), sorted.end(),
                                 [](const Overlay& a, const Overlay& b) { return a.layer < b.layer; });
                for (const auto& o : sorted) {
                    if (o.scrim > 0.0f)
                        draws_.fill_rect(Rect{Vec2{}, size_ * dpi_}, colors::black.fade(o.scrim));
                    render::paint(o.content, draws_, po);
                }
            }
            if (cfg_.keyboard_navigation && input_.focus_visible()) paint_focus_ring();
        }
        frame.widget_cpu_ms = platform::thread_cpu_ms() - cpu0;

        // A widget mid-motion asked for another frame during the view, or
        // layout changed a scroll region's size (a scrollbar drawn from last
        // frame's numbers is now stale and needs one more pass).
        update_cursor();   // the view may have changed under a still pointer
        // ...and so may HOVER: a closed menu, a scrolled list, a rebuilt row.
        // Re-resolve it against the new layout so the right thing is lit
        // without a mouse wiggle; enter/leave handlers (on_enter/on_leave)
        // run, queued like any handler message.
        {
            const Vec2 p = input_.cursor();
            const Overlay* over = overlays_.empty() ? nullptr : overlays_.hit(p);
            bool modal_blocks = false;
            if (over == nullptr) for (const auto& o : overlays_.items()) modal_blocks = modal_blocks || o.dismiss == Dismiss::modal;
            static const Node empty{};
            const auto changed = input_.rehover(over ? over->content : (modal_blocks ? empty : tree_));
            if (!changed.empty()) {
                for (const auto& g : changed) collect_handlers(g);
                dirty_ = true;
            }
        }
        // A changed scroll measurement owes one more frame (the view drew its
        // bar from the old one). A layout that reads it converges in a frame or
        // two; one that keeps changing with no input is feeding its own output
        // back (a size computed from `viewport` that changes `viewport`) and
        // would redraw -- visibly alternating -- forever. Bound it: after a few
        // such frames in a row stop owing them, keep the last picture, and say
        // which pattern to look for. Any frame where it holds still starts it over.
        const bool geometry_moved = take_scroll_geometry_changed();
        const bool owed_anyway = animation_was_requested() || tracked_.animating() || tip_waiting_ ||
                                 starting_pending_ || frames_on_;
        if (!geometry_moved || owed_anyway || input_since_render_) geometry_streak_ = 0;
        else ++geometry_streak_;
        const bool geometry_owed = geometry_moved && geometry_streak_ <= kGeometryRetries;
        if (geometry_moved && geometry_streak_ == kGeometryRetries + 1 && !geometry_warned_) {
            geometry_warned_ = true;
            ::mayag::diag::say(
                "mayag: a scroll view's measured size kept changing for %d frames with no input.\n"
                "       The view probably sizes something from ScrollState::viewport/content that\n"
                "       changes that measurement again (it alternates instead of settling).\n"
                "       Stopped redrawing for it; size from the parent's space instead.\n",
                kGeometryRetries + 1);
        }
        motion_pending_ = animation_was_requested() || tracked_.animating() ||
                          tip_waiting_ ||
                          geometry_owed ||
                          glyphs_owed_ ||   // glyphs skipped for a flood's budget come next frame
                          // A `starting(...)` look lasts exactly one frame;
                          // the next one is owed or it would stick forever.
                          starting_pending_;
        // Something drawn this frame steps at a known time (a spinner's next
        // glyph): draw again then, from the frame clock itself -- not from a
        // model clock some message has to move. (core/motion.hpp:
        // request_frame_at / stepper.)
        change_at_ = frame_requested_at();

        frame.instances  = static_cast<std::uint32_t>(draws_.size());
        frame.draw_calls = static_cast<std::uint32_t>(draws_.batches().size());
        { ScopedTimer t{frame.render_ms};
          // what the main window's GPU is about to upload, so every child window gets it too
          const Rect cov = cfg_.fonts->atlas().dirty_region(), col = cfg_.fonts->atlas().color_dirty_region();
          if (frame_counter_ == 1) startup::mark("first frame: painted, presenting");
          // the compositor's part of the window's look (a no-op when unchanged)
          if constexpr (platform::has<W, platform::cap::shapes_backdrop>)
              window_.set_backdrop(platform::WindowBackdrop{theme_.window_blur, theme_.window_radius});
          // given away: nothing below reads it, and the next frame starts with clear()
          window_.present(std::move(draws_), theme_.background.fade(theme_.window_opacity));
          note_main_uploads(cov, col); }
        // child windows follow the model on the same frame
        reconcile_children(model);
        if (!children_.empty()) {
            dirty_children_ = true;
            const double cdt = std::clamp(time_ - std::exchange(child_time_, time_), 0.0, 0.1);
            draw_children(model, cdt);
        }
        sync_text_input();
        if (frame_counter_ == 1 && startup::enabled()) {
            ::mayag::diag::say("mayag: startup first frame: view %.1f cascade %.1f layout %.1f paint %.1f render %.1f ms\n",
                         frame.view_ms, frame.cascade_ms, frame.layout_ms, frame.paint_ms, frame.render_ms);
            startup::mark("first frame presented");
        }
        latency_.record(frame);
        // The frame's own CPU work, not its wall time: a present that waits
        // for the vblank is not a cost a flood should space frames by.
        last_draw_cost_ = std::chrono::duration_cast<duration_t>(std::chrono::duration<double, std::milli>(frame.cpu_ms()));
        // MAYAG_SLOW_MS=N: every frame whose CPU work took over N ms, by stage.
        static const double slow_ms = [] { const char* e = std::getenv("MAYAG_SLOW_MS"); return e ? std::atof(e) : 0.0; }();
        if (slow_ms > 0.0 && frame.cpu_ms() > slow_ms)
            ::mayag::diag::say("mayag: slow frame %.2f ms: input %.2f update %.2f view %.2f cascade %.2f layout %.2f paint %.2f render %.2f (widget cpu %.2f)\n",
                         frame.cpu_ms(), frame.input_ms, frame.update_ms, frame.view_ms, frame.cascade_ms, frame.layout_ms,
                         frame.paint_ms, frame.render_ms, frame.widget_cpu_ms);
        if (framestats_) report_frames();
        // Frames nobody asked for. Frames the user is driving (moving the
        // pointer over a live view) don't count.
        if (input_since_render_) busy_.idle();
        else busy_.frame_presented(time_);
        input_since_render_ = false;
        if (busy_.busy() && !busy_warned_ && !cfg_.continuous_animation) {
            busy_warned_ = true;
            ::mayag::diag::say(
                "mayag: rendering continuously at %.0f fps for several seconds.\n"
                "       Something keeps asking for frames: an on_frame subscription\n"
                "       that is always on, or a spring that never settles.\n"
                "       An idle mayag app should sit at 0%% CPU.\n",
                busy_.frame_rate());
        }
        if (!animating()) busy_.idle();
    }

    W&                  window_;
    AppConfig           cfg_;
    std::optional<jaal::platform::native_reactor::registration> reg_;
    bool                poll_window_ = false;   // attached window has no fd (Cocoa)
    bool                external_loop_ = false; // a foreign loop drives input and frames
    mutable bool        poll_only_ = false;     // owes_frame() said yes only to poll
    std::uint64_t       emitted_ = 0;           // input events that produced a Msg
    time_point   next_poll_{};
    std::function<std::size_t(const window_events&)> cx_;
    std::function<void(int)> stop_;
    std::function<void()> live_kernel_;   // draw now, from an OS modal loop

    std::optional<detail::StackBindings> bindings_;
    Node                tree_{};
    DrawList            draws_{};
    bool away_on_ = [] { const char* e = std::getenv("MAYAG_KEEP_AWAY"); return !(e && *e == '0'); }();
    Interaction         input_{};
    OverlayList         overlays_;
    TrackedSet          tracked_;
    CursorShape         current_cursor_ = CursorShape::arrow;

    Vec2                size_{};
    float               dpi_ = 1.0f;
    SafeArea safe_{};
    double              time_ = 0.0;
    // The cascade's frame state: transitions in flight, the time they owe,
    // and which nodes existed last frame (for `starting(...)`).
    const Clock*        clock_ = nullptr;   // the kernel's, when it has state (sim)
    Clock               own_clock_{};
    StyleMotion         motion_{};
    std::vector<HandlerResult> handled_{};
    bool                handler_type_warned_ = false;
    bool                springs_ = false;
    Theme               theme_{};        // what this frame is drawn in
    Theme               theme_from_{};   // a morph runs from here...
    Theme               theme_to_{};     // ...to here (the program's theme)
    bool                theme_seen_ = false;
    bool                morphing_ = false;
    float               morph_x_ = 1.0f, morph_v_ = 0.0f;
    double              morph_dt_ = 0.0;
    double              motion_dt_ = 0.0;
    std::unordered_set<std::uint64_t> seen_ids_{};
    std::unordered_set<std::uint64_t> seen_next_{};   ///< this frame's, while its passes run
    bool                seen_ids_valid_ = false;
    bool                starting_pending_ = false;
    time_point   start_{};
    bool                dirty_ = true;
    bool                away_ = false, resized_ = false;   // nobody can see it; it has a size not drawn yet
    bool                draw_owed_ = false;     // a draw was held back for pacing
    int                 draws_in_slot_ = 0;     // frames drawn in drawn_slot_
    bool                tick_pending_ = false;  // a frame tick was dispatched; draw it next
    time_point   last_draw_{};
    duration_t   last_draw_cost_{};         // how long the last draw took (SetBacklog spaces frames by it)
    bool         backlog_ = false;          // SetBacklog: the program is behind a flood
    time_point   backlog_until_{};          // ...until then, unless renewed
    time_point   hold_until_{};             // a draw held behind a full queue (see present())
    pacing::Hold<time_point> hold_;         // a held draw's deadline, decided once (pacing rule 1)
    time_point   held_since_{};
    time_point   vblank_{};                 // a refresh boundary (set at start)
    duration_t     period_ = std::chrono::duration_cast<duration_t>(kFramePeriod);
    std::int64_t        drawn_slot_ = -1;                       // slot of the last draw
    bool                latched_ = false;                       // that slot had its late draw
    std::uint64_t       display_seq_ = 0;
    bool                motion_pending_ = false;
    double              change_at_ = -1.0;      ///< the view's next scheduled change (Ctx::time), or < 0

    bool                frames_on_ = false;
    std::function<typename P::Msg(double)> frame_make_;
    time_point   next_frame_{};
    std::optional<time_point> last_tick_;
    std::optional<time_point> booked_tick_;   ///< the vblank the next tick is booked for (pacing rule 6)
    std::uint64_t janks_ = 0, ticks_ = 0;   ///< animation ticks that skipped a refresh / all, mid-motion
  public:
    /// Mid-motion animation frames that skipped a refresh (judder), of all.
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> judder() const noexcept { return {janks_, ticks_}; }
  private:

    std::uint64_t       frame_counter_ = 0;
    // MAYAG_FRAMESTATS=1: print per-stage means about once a second.
    bool framestats_ = [] { const char* e = std::getenv("MAYAG_FRAMESTATS"); return e && *e && *e != '0'; }();
    double framestats_at_ = 0.0;
    std::size_t framestats_frames_ = 0;
    void report_frames() {
        ++framestats_frames_;
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (framestats_at_ == 0.0) framestats_at_ = now;
        if (now - framestats_at_ < 1.0) return;
        const FrameTiming m = latency_.mean(framestats_frames_);
        std::uint64_t skipped = 0;
        if constexpr (platform::has<W, platform::cap::counts_skipped_frames>) skipped = window_.frames_skipped();
        const auto ms = std::exchange(memos_.stats, {});
        const auto ps = std::exchange(paint_cache_.stats, {});
        ::mayag::diag::say("mayag: paint cache hits %llu  misses %llu%s\n", static_cast<unsigned long long>(ps.hits),
                     static_cast<unsigned long long>(ps.misses),
                     verify_paint_ ? ("  replays that were not what is painted now: " + std::to_string(ps.wrong)).c_str() : "");
        ::mayag::diag::say("mayag: memo hits %llu  misses: new %llu, taken %llu, unready %llu, hover %llu\n",
                     static_cast<unsigned long long>(ms.hits), static_cast<unsigned long long>(ms.miss_new),
                     static_cast<unsigned long long>(ms.miss_taken), static_cast<unsigned long long>(ms.miss_unready),
                     static_cast<unsigned long long>(ms.miss_interaction));
        ::mayag::diag::say("mayag: %zu frames  view %.3f  cascade %.3f  layout %.3f  paint %.3f  render %.3f  = %.3f ms  (%u instances, %u draws, %llu identical skipped)  wanted by: %s%s\n",
                     framestats_frames_, m.view_ms, m.cascade_ms, m.layout_ms, m.paint_ms, m.render_ms, m.cpu_ms(),
                     m.instances, m.draw_calls, static_cast<unsigned long long>(skipped),
                     *frame_reason() ? frame_reason() : "-", change_at_ >= 0.0 ? " + a booked step" : "");
        framestats_at_ = now;
        framestats_frames_ = 0;
    }
    int                 coalesced_moves_ = 0;
    LatencyStats        latency_{};
    MemoCache           memos_{};
    render::PaintCache  paint_cache_{};
    // MAYAG_MEMO=0 turns memo() off (to check it changes nothing).
    bool memo_on_ = [] { const char* e = std::getenv("MAYAG_MEMO"); return e == nullptr || *e != '0'; }();
    // MAYAG_VERIFY_PAINT=1: every replay is checked against the subtree painted anew (PaintCache::set_verify).
    bool verify_paint_ = [] { const char* e = std::getenv("MAYAG_VERIFY_PAINT"); return e != nullptr && *e != '\0' && *e != '0'; }();
    std::uint64_t       interaction_reads_ = 0;
    // The world lane: one worker for every world effect, in order, so I/O
    // never runs on the UI thread. Made on first use; drained by release().
    // On for every real window; the scripted window (headless, simulated)
    // runs them inline, deterministic. Decided by type, not at runtime, so
    // init()'s effects -- run while the kernel is being built -- obey it too.
    std::optional<jaal::kernel::pool> world_lane_;
    bool                world_lane_on_ = !platform::has<W, platform::cap::scripted>;
    typo::LcdMode       lcd_want_ = typo::LcdMode::off;   ///< SetTextLcd's request; the window may refuse it
    std::uint64_t       world_posted_ = 0;
    // The clipboard lane: reads only (they may wait on a hung clipboard
    // owner), apart from the world lane so they can't hold up pty writes.
    struct Paste {
        std::function<typename P::Msg(std::string)> make;   // runs on the loop
        jaal::kernel::job_result<std::string>       text;
    };
    std::optional<jaal::kernel::pool> clip_lane_;
    std::vector<Paste>  pastes_;
    struct DataPaste {   // ReadClipboardData: the types known, the data reading
        std::function<typename P::Msg(ClipboardData)>        make;
        ClipboardData                                         d;
        std::vector<std::string>                              asked;
        jaal::kernel::job_result<std::vector<std::string>>    data;
    };
    std::vector<DataPaste> data_pastes_;
    // LoadFont: families read on the font lane, then kept by (name, cuts)
    struct FontBox {
        std::unique_ptr<typo::system::LoadedFamily> f;
        std::vector<typo::system::LoadedFamily>     list;   // a fallback list's families
    };
    struct FontJob {
        FontFamily                                     role;
        std::string                                    key;
        std::function<typename P::Msg(std::string)>    done;   // runs on the loop
        jaal::kernel::job_result<FontBox>              loaded;
        std::uint64_t                                  seq = 0;   // the ask's order (font_latest_)
        bool                                           fallback = false;   // LoadFont::fallbacks
    };
    std::optional<jaal::kernel::pool> font_lane_;
    std::vector<FontJob> font_jobs_;
    struct FontDone { FontFamily role; std::string key; std::function<typename P::Msg(std::string)> done; std::uint64_t seq = 0; bool fallback = false; };
    std::vector<FontDone> fonts_done_;   // ready at once (cached, scripted): attached by take_fonts
    std::uint64_t font_seq_ = 0;
    std::array<std::uint64_t, font_family_count> font_latest_{};   // per role: the newest ask, the only one shown
    std::array<std::uint64_t, font_family_count> fallback_latest_{};   // the same, for fallback lists
    std::unordered_map<std::string, typo::system::LoadedFamily> fonts_loaded_;
    std::unordered_map<std::string, std::vector<typo::system::LoadedFamily>> fallbacks_loaded_;
    [[nodiscard]] static std::string font_key(std::string_view fam, bool all) {
        return std::string{fam} + (all ? "\x01" : "\x02");
    }
    /// MAYAG_FONT_TRACE=1: every LoadFont asked and every face attached.
    [[nodiscard]] static bool font_trace() noexcept {
        static const bool on = [] { const char* e = std::getenv("MAYAG_FONT_TRACE"); return e != nullptr && *e != '\0' && *e != '0'; }();
        return on;
    }
    // A role to a loaded family (or to nothing, when it isn't installed).
    // Every memoised subtree measured text with the old face: dropped.
    void attach_font(FontFamily role, const typo::system::LoadedFamily& f) {
        if (font_trace()) ::mayag::diag::say("mayag: font  in    role %zu  '%s'  %zu cuts\n", index_of(role), f.name.c_str(), f.cuts.size());
        if (f.empty()) cfg_.fonts->unset_family(role);
        else (void)typo::system::attach_loaded(*cfg_.fonts, role, f);
        memos_.forget_all();
        dirty_ = true;
    }
    // A role's fallback list (LoadFont::fallbacks); answers the names found.
    std::string attach_fallbacks(FontFamily role, const std::vector<typo::system::LoadedFamily>& list) {
        std::string names = typo::system::attach_fallbacks(*cfg_.fonts, role, list);
        if (font_trace()) ::mayag::diag::say("mayag: font  in    role %zu  fallbacks '%s'\n", index_of(role), names.c_str());
        memos_.forget_all();
        dirty_ = true;
        return names;
    }
    BusyLoopDetector    busy_{};
    bool                busy_warned_ = false;
    time_point          owed_since_{};          // first put-off of the owed draw (may_put_off)
    bool                put_off_warned_ = false;
    static constexpr std::chrono::milliseconds kMaxPutOff{150};
    bool                input_since_render_ = false;
    std::size_t         emitted_at_tick_ = 0;   // emitted_ at the last frame tick
    std::size_t         last_issue_count_ = static_cast<std::size_t>(-1);
    // scroll measurements that keep changing with no input (see draw_impl)
    static constexpr int kGeometryRetries = 4;
    int                 geometry_streak_ = 0;
    bool                geometry_warned_ = false;
    bool                glyphs_owed_ = false;   // the last frame skipped glyphs for a flood's budget
};

}  // namespace mayag
