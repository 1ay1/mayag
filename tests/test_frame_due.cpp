// tests/test_frame_due.cpp — a frame the host owes is drawn, whatever the wake-up timing
//
// The real window_host -- present() and every pacing rule in it -- on a
// window whose frames queue one deep behind the vblank (Win32's flip model:
// the host holds each draw for its refresh's late-latch point), driven the
// way jaal::run drives it: input read the moment it arrives (on_ready ->
// pump), the loop asleep until wait_hint(), every timer waking 0-3 ms LATE
// (Windows' timer slop), present() only when the model changed or
// owes_frame() says so. jaal's own guard (frame_deadline) is left OUT: this
// is the host alone, answering the questions it is asked.
//
// The case: the pointer moves between controls. Hover is the host's state,
// not the model's -- nothing folds, the model never changes, and only
// owes_frame() can get the frame drawn. It used to re-decide the deadline
// from each wake-up, and a wake a hair past the latch point saw the NEXT
// refresh's -- every refresh. The highlight waited for some unrelated
// message (Win32, by hand: hover->draw p50 450 ms, max 1 s). For every seed:
//
//   drawn    each hover change is on screen within two refreshes
//   agree    whenever frame_due() has come, owes_frame() says so
//   no spin  the loop never asks again at once, over and over (a frame owed
//            that present() neither draws nor books for later)
//
// Deterministic: simulated clock, fixed-seed LCG, no threads, no GPU.

#include <mayag/mayag.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <variant>
#include <vector>

using namespace mayag;
using namespace mayag::dsl;
using namespace std::chrono_literals;

namespace {

int fails = 0;
void ok(bool c, const std::string& what) {
    std::printf("  %s %s\n", c ? "ok  " : "FAIL", what.c_str());
    if (!c) ++fails;
}

struct Rng {
    std::uint64_t s;
    std::uint64_t next() { s = s * 6364136223846793005ull + 1442695040888963407ull; return s >> 33; }
    std::chrono::nanoseconds upto(std::chrono::nanoseconds max) {
        return std::chrono::nanoseconds{static_cast<std::int64_t>(next() % static_cast<std::uint64_t>(max.count() + 1))};
    }
};

using sim_clock = jaal::platform::sim_clock;
using tp        = sim_clock::time_point;

/// Two controls and nothing that ever changes the model.
std::string words;   ///< what stands between them (a new size draws it)
struct Two {
    struct Model {};
    struct Never {};
    using Msg = std::variant<Never>;
    using Cmd = mayag::Cmd<Msg>;
    static Cmd init(Model&) { return {}; }
    static Cmd update(Model&, Never) { return {}; }
    static Node view(const Model&) {
        return h(box() | size(80, 40) | dsl::id<"a">, box() | size(80, 40) | dsl::id<"b">, text_owned(words))
             | gap(20) | pad(10) | width(pct(100)) | height(pct(100));
    }
};

/// A window whose frames queue one deep (cap::reports_queue_full, and no
/// replacing): the pacing Win32 gets. It notes when each frame is presented.
struct OneDeep : platform::Headless {
    explicit OneDeep(platform::Headless&& h) : platform::Headless(std::move(h)) {}
    [[nodiscard]] bool frame_queue_full() const noexcept { return false; }
    void present(const DrawList& dl, Color<Srgb> clear) {
        presented.push_back(*sim_now);
        platform::Headless::present(dl, clear);
    }
    [[nodiscard]] bool out_of_sight() const noexcept { return away; }
    bool      away = false;
    const tp* sim_now = nullptr;
    std::vector<tp> presented;
};

/// A finger on a list that glides on by itself: each move of it moves the
/// model, and the frame clock runs all the while.
struct Glide {
    struct Tick { double dt; };
    struct At { float x; };
    struct Model { double ran = 0.0; float x = 0.0f; };
    using Msg = std::variant<Tick, At>;
    using Cmd = mayag::Cmd<Msg>;
    using Sub = mayag::Sub<Msg>;
    static Cmd init(Model&) { return {}; }
    static Cmd update(Model& m, Tick t) { m.ran += t.dt; return {}; }
    static Cmd update(Model& m, At a) { m.x = a.x; return {}; }
    static std::optional<Msg> on(const Model&, const MouseMove& e) { return At{e.position.x}; }
    static Sub subscribe(const Model&) { return Sub::on_frame([](double dt) { return Tick{dt}; }); }
    static Node view(const Model& m) { return (box() | width(20.0f + static_cast<float>(m.ran * 10.0)) | height(20.0f + m.x * 0.01f)).build(); }
};

/// A window that shows the newest of the frames given it in a refresh (MAILBOX).
struct Newest : OneDeep {
    explicit Newest(platform::Headless&& h) : OneDeep(std::move(h)) {}
    [[nodiscard]] bool replaces_queued_frames() const noexcept { return true; }
};

template <class Program, class Window>
struct RigOf {
    using host_type   = window_host<Program, Window, sim_clock>;
    using event_type  = jaal::kernel_event_t<host_type>;
    using kernel_type = jaal::kernel::kernel<Program, event_type, sim_clock>;

    struct context {
        RigOf& r;
        std::size_t emit(const window_events& ev) { return r.kernel.route(jaal::to_kernel_event<event_type>(ev), r.fwd); }
        void stop(int code) { r.kernel.stop(code); }
    };

    static AppConfig config(double budget) {
        AppConfig c;
        c.raster_budget_ms = budget;
        c.size = {300, 80};
        c.log_renderer = false;
        c.fonts = typo::system::default_stack();
        return c;
    }

    AppConfig   cfg;
    tp          now{};
    Window      window{std::move(*platform::Headless::open(mayag::detail::window_config(cfg)))};
    host_type   host{window, cfg};
    jaal::forward_host<host_type, event_type> fwd{host};
    kernel_type kernel{kernel_type::start(fwd, sim_clock{}, mayag::detail::kernel_options(cfg), [] {})};
    context     cx{*this};

    explicit RigOf(double budget = 0.0) : cfg(config(budget)) {
        window.sim_now = &now;
        host.set_clock(kernel.clock());
    }
    void set(tp t) { now = t; kernel.clock().set(t); }
};

using Rig = RigOf<Two, OneDeep>;

struct Result { int hovers = 0; int late = 0; int disagree = 0; int spins = 0; std::chrono::nanoseconds worst{}; };

Result run(std::uint64_t seed) {
    Rig r;
    Rng rng{seed};
    Result out;
    const auto period = std::chrono::nanoseconds{16'666'667};

    // The first frame (jaal draws it unconditionally) -- held, on this queue,
    // for the first refresh's latch point: the loop sleeps until it is drawn.
    (void)r.kernel.step(r.fwd);
    r.host.present(r.kernel);
    for (int i = 0; i < 100 && r.window.presented.empty(); ++i) {
        const auto hint = r.host.wait_hint();
        if (!hint) break;
        r.set(r.now + *hint);
        if (r.kernel.step(r.fwd).model_changed || r.host.owes_frame()) r.host.present(r.kernel);
    }
    const auto a = r.host.node_rect("a"), b = r.host.node_rect("b");
    if (!a || !b) { ok(false, "controls laid out by the first frame"); return out; }

    tp t = r.now;
    const tp end = t + 3s;
    // The pointer: on one control for 30-120 ms, moving every 1-8 ms (mouse
    // rate), then onto the other -- or off the window -- a hover change.
    int where = 0;   // 0 a, 1 b, 2 off
    tp next_input = t + 20ms;
    tp next_jump = next_input + 30ms + rng.upto(90ms);
    std::optional<tp> changed_at;   // a hover change not yet on screen
    int zero_waits = 0;

    while (t < end) {
        // asleep until the host's hint (late by the timer's slop) or input
        const auto hint = r.host.wait_hint();
        const tp timer = hint ? t + *hint + rng.upto(3ms) : tp::max();
        const bool input = next_input <= timer;
        const tp wake = input ? next_input : timer;
        zero_waits = wake == t ? zero_waits + 1 : 0;
        if (zero_waits > 1000) { ++out.spins; break; }
        t = wake;
        r.set(t);

        if (input) {   // on_ready: the window's fd is readable, the host pumps
            if (t >= next_jump) {
                where = (where + 1 + static_cast<int>(rng.next() % 2)) % 3;
                next_jump = t + 30ms + rng.upto(90ms);
                if (!changed_at) changed_at = t;
                ++out.hovers;
            }
            const Rect& on = where == 0 ? *a : *b;
            const Vec2 p = where == 2 ? Vec2{-1, -1}
                                      : Vec2{on.origin.x + 5.0f + static_cast<float>(rng.next() % 70),
                                             on.origin.y + 5.0f + static_cast<float>(rng.next() % 30)};
            r.window.push(MouseMove{p, Vec2{}, Mods{}});
            r.host.pump(r.cx);
            next_input = t + 1ms + rng.upto(7ms);
        }

        // agree: a frame frame_due() says has come, owes_frame() owes
        if (const auto due = r.host.frame_due(t); due && *due <= t && !r.host.owes_frame()) ++out.disagree;

        const auto before = r.window.presented.size();
        const auto turn = r.kernel.step(r.fwd);
        if (turn.model_changed || r.host.owes_frame()) r.host.present(r.kernel);
        if (changed_at && r.window.presented.size() > before) {
            const auto took = t - *changed_at;
            if (took > out.worst) out.worst = took;
            if (took > 2 * period) ++out.late;
            changed_at.reset();
        }
        // one never drawn at all is the latest of all
        if (changed_at && t - *changed_at > 2 * period + 3ms) { ++out.late; out.worst = std::max(out.worst, t - *changed_at); changed_at.reset(); }
    }
    return out;
}

/// Nobody can see it: no frame is drawn or waited for, whatever changes. Back
/// in sight, it is drawn at once.
void out_of_sight() {
    std::printf("-- out of sight\n");
    Rig r;
    const auto turn = [&] { if (r.kernel.step(r.fwd).model_changed || r.host.owes_frame()) r.host.present(r.kernel); };
    const auto settle = [&] {
        for (int i = 0; i < 100; ++i) {
            const auto hint = r.host.wait_hint();
            if (!hint) return;
            r.set(r.now + *hint);
            turn();
        }
    };
    r.host.present(r.kernel);
    settle();
    const auto a = r.host.node_rect("a");
    const auto drawn = r.window.presented.size();
    ok(a && drawn > 0, "drawn while in sight");
    if (!a) return;
    const auto hover = [&](Vec2 p) { r.window.push(MouseMove{p, Vec2{}, Mods{}}); r.host.pump(r.cx); turn(); };
    r.window.away = true;
    hover(a->origin + Vec2{5, 5});
    hover({-1, -1});
    hover(a->origin + Vec2{5, 5});
    r.set(r.now + 1s);
    turn();
    ok(r.window.presented.size() == drawn, "out of sight: nothing drawn");
    ok(!r.host.wait_hint() && !r.host.owes_frame(), "out of sight: nothing to wake up for");
    r.window.away = false;
    r.host.pump(r.cx);
    ok(r.host.owes_frame(), "back in sight: a frame is owed");
    turn();
    settle();
    ok(r.window.presented.size() > drawn, "back in sight: drawn");
    const auto then = r.window.presented.size();
    r.window.away = true;
    r.window.push(ResizeEvent{{320, 90}, 1.0f, {}});
    r.host.pump(r.cx);
    turn();
    settle();
    ok(r.window.presented.size() > then, "a new size is drawn out of sight too");
}

/// Input draws a frame ahead of the clock's next, on a window that shows the
/// newest: the clock keeps to the display all the same. It counted each as a
/// refresh of its own, and booked the next one further off with every move: a
/// list ran too fast under the finger, and stood still when it left (a Pixel
/// 6a: 311 ms).
void finger(std::chrono::nanoseconds every) {
    std::printf("-- a finger that moves every %.1f ms, and leaves\n", std::chrono::duration<double, std::milli>(every).count());
    const auto period = std::chrono::nanoseconds{16'666'667};
    std::chrono::nanoseconds rest{};
    double drift = 0.0;
    for (std::uint64_t seed = 1; seed <= 20; ++seed) {
        RigOf<Glide, Newest> r;
        Rng rng{seed};
        const auto turn = [&] { if (r.kernel.step(r.fwd).model_changed || r.host.owes_frame()) r.host.present(r.kernel); };
        r.host.present(r.kernel);
        tp next_input = r.now + 100ms;
        const tp lifts = r.now + 1100ms, end = lifts + 600ms;
        tp from{}, last{};   // the clock's frames: the first under the finger, the last
        double ran = 0.0;
        while (r.now < end) {
            const auto hint = r.host.wait_hint();
            const tp timer = hint ? r.now + *hint + rng.upto(1ms) : tp::max();
            const bool input = next_input <= timer && next_input < lifts;
            if (!input && timer == tp::max()) break;
            r.set(input ? next_input : timer);
            const double before = r.kernel.model().ran;
            if (input) {
                r.window.push(MouseMove{Vec2{static_cast<float>(rng.next() % 300), 20.0f}, Vec2{}, Mods{}});
                r.host.pump(r.cx);
                next_input = r.now + every - 500us + rng.upto(1ms);
            }
            for (int i = 0; i < 3; ++i) turn();   // (a frame's own message is folded at once, and drawn)
            if (r.kernel.model().ran == before) continue;
            if (from == tp{} && r.now > tp{} + 100ms) { from = r.now; ran = r.kernel.model().ran; }
            if (last != tp{} && r.now > lifts - 50ms) rest = std::max(rest, r.now - last);
            last = r.now;
            drift = std::max(drift, std::abs((r.kernel.model().ran - ran) - std::chrono::duration<double>(last - from).count()));
        }
        if (last < end - 2 * period) rest = std::max(rest, end - last);
    }
    ok(rest <= 2 * period + 2ms, "it glides on when the finger leaves (longest rest " + std::to_string(std::chrono::duration<double, std::milli>(rest).count()) + " ms)");
    ok(drift <= 0.034, "a second of motion a second, moved or not (off by " + std::to_string(drift * 1e3) + " ms)");
}

/// Glyphs never drawn before, more of them than a frame's budget: they come
/// over several frames, all of them, and then it rests.
void budget(double ms) {
    std::printf("-- a raster budget of %g ms\n", ms);
    words.clear();
    Rig r{ms};
    const auto settle = [&] {
        for (int i = 0; i < 500; ++i) {
            const auto hint = r.host.wait_hint();
            if (!hint) return;
            r.set(r.now + *hint);
            if (r.kernel.step(r.fwd).model_changed || r.host.owes_frame()) r.host.present(r.kernel);
        }
    };
    const auto draw = [&](float w) {
        const auto drawn = r.window.presented.size();
        r.window.push(ResizeEvent{{w, 90}, 1.0f, {}});
        r.host.pump(r.cx);
        if (r.kernel.step(r.fwd).model_changed || r.host.owes_frame()) r.host.present(r.kernel);
        settle();
        return r.window.presented.size() - drawn;
    };
    r.host.present(r.kernel);
    settle();
    const auto idle = draw(700);
    words = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    const auto frames = draw(710);
    const auto left = r.cfg.fonts->deferred();
    ok(ms > 0.0 ? left > 0 && frames >= idle + 20 : left == 0 && frames <= idle + 1, std::to_string(frames) + " frames for 26 new letters");
    ok(!r.host.wait_hint() && !r.host.owes_frame(), "and then it rests");
    (void)draw(720);
    ok(r.cfg.fonts->deferred() == left, "with none of them missing");
    words.clear();
}

}  // namespace

int main() {
    std::printf("-- frame due: hover changes on a one-deep (Win32) queue, late timers\n");
    Result all;
    for (std::uint64_t seed = 1; seed <= 40; ++seed) {
        const auto r = run(seed);
        all.hovers += r.hovers;
        all.late += r.late;
        all.disagree += r.disagree;
        all.spins += r.spins;
        all.worst = std::max(all.worst, r.worst);
    }
    const auto ms = [](std::chrono::nanoseconds d) { return std::to_string(std::chrono::duration<double, std::milli>(d).count()); };
    ok(all.hovers > 500, "the pointer changed hover " + std::to_string(all.hovers) + " times over 40 seeds");
    ok(all.late == 0, "drawn: every hover change on screen within two refreshes (" + std::to_string(all.late) +
                          " late, worst " + ms(all.worst) + " ms)");
    ok(all.disagree == 0, "agree: owes_frame() whenever frame_due() has come (" + std::to_string(all.disagree) + " not)");
    ok(all.spins == 0, "no spin: the loop never re-asks at once forever (" + std::to_string(all.spins) + " runs spun)");
    out_of_sight();
    finger(12ms);
    finger(5ms);
    finger(40ms);
    budget(0.0);
    budget(1e-6);
    // (what a phone asks for, on the displays phones have: a frame has time for more than its glyphs)
    ok(raster_budget_for(5.0, 16'666'667ns) == 5.0, "5 ms of glyphs a frame at 60 Hz");
    ok(raster_budget_for(5.0, 8'333'333ns) < 2.6 && raster_budget_for(5.0, 8'333'333ns) > 2.4, "...half of it at 120");
    ok(raster_budget_for(0.0, 8'333'333ns) == 0.0, "...and no budget stays none");
    std::printf("%s\n", fails == 0 ? "PASS" : "FAILED");
    return fails == 0 ? 0 : 1;
}
