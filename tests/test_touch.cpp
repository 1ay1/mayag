// Fingers as events (platform/touch.hpp) and the safe area, on any machine:
// no phone, no clock, no window system.

#include <mayag/mayag.hpp>
#include <mayag/platform/touch.hpp>

#include <cmath>
#include <cstdio>
#include <vector>

using namespace mayag;
using platform::TouchGestures;
using platform::TouchInput;

namespace {
int failures = 0, checks = 0;
void check(bool ok, const char* what) {
    ++checks;
    if (!ok) { ++failures; std::printf("  FAIL  %s\n", what); }
}

struct Hand {
    TouchGestures g;
    std::vector<Event> out;
    void feed(TouchInput::Kind k, double t, std::vector<Vec2> at, int id = 0) {
        TouchInput in{.kind = k, .id = id, .time = t};
        for (const Vec2 p : at) { in.points[static_cast<std::size_t>(in.count)] = {in.count, p}; ++in.count; }
        g.feed(in, out);
    }
    void down(double t, Vec2 p) { feed(TouchInput::Kind::down, t, {p}); }
    void move(double t, Vec2 p) { feed(TouchInput::Kind::move, t, {p}); }
    void up(double t, Vec2 p) { feed(TouchInput::Kind::up, t, {p}); }
    template <class T> std::vector<T> all() const {
        std::vector<T> v;
        for (const Event& e : out) if (const T* x = std::get_if<T>(&e)) v.push_back(*x);
        return v;
    }
    Vec2 scrolled() const { Vec2 s{}; for (const auto& e : all<ScrollEvent>()) s = s + e.delta; return s; }
};

void taps() {
    Hand h;
    h.down(1.0, {50, 60});
    check(h.out.empty(), "a finger down is nothing yet: it may be a drag");
    h.up(1.05, {51, 60});
    const auto d = h.all<MouseDown>();
    check(d.size() == 1 && d[0].click_count == 1 && h.all<MouseUp>().size() == 1, "a tap is one click");
    h.down(1.20, {52, 62}); h.up(1.25, {52, 62});
    check(h.all<MouseDown>().back().click_count == 2, "a second soon after, near it: a double click");
    h.down(3.0, {52, 62}); h.up(3.05, {52, 62});
    check(h.all<MouseDown>().back().click_count == 1, "one much later is a first one again");
    h.down(3.15, {200, 300}); h.up(3.2, {200, 300});
    check(h.all<MouseDown>().back().click_count == 1, "so is one somewhere else");
}

void drags() {
    Hand h;
    h.down(1.0, {100, 400});
    h.move(1.01, {100, 396});
    check(h.out.empty(), "a finger that trembles drags nothing");
    for (int i = 1; i <= 10; ++i) h.move(1.01 + 0.01 * i, {100.0f + static_cast<float>(i), 396.0f - 10.0f * static_cast<float>(i)});
    const Vec2 s = h.scrolled();
    check(std::abs(s.y + 104.0f - TouchGestures::kSlop) < 1.0f, "what is dragged follows the finger, but for the slop");
    check(s.x == 0.0f, "a drag begun along one axis stays on it");
    {
        Hand k;
        k.down(1.0, {100, 400}); k.move(1.02, {100, 380}); k.move(1.04, {160, 380});
        const auto e = k.all<ScrollEvent>();
        check(e.size() == 2 && e.back().delta == Vec2{} && e.back().at == Vec2{160, 380}, "across its axis it scrolls nothing, and is still followed");
    }
    const auto one_way = [](const Hand& k) { const Vec2 by = k.scrolled(); return (by.x == 0.0f) != (by.y == 0.0f); };
    for (int deg = 0; deg < 360; deg += 5) {
        const float a = static_cast<float>(deg) * 0.0174533f;
        Hand k;
        k.down(1.0, {300, 300});
        // (on its way the finger drifts, and now and then goes only sideways)
        for (int i = 1; i <= 12; ++i) { const float r = 9.0f * static_cast<float>(i); k.move(1.0 + 0.01 * i, {300 + r * std::cos(a) + (i % 3 == 0 ? 6.0f : 0.0f), 300 + r * std::sin(a)}); }
        k.up(1.13, {300, 300});
        for (double t = 1.14; k.g.gliding() && t < 6.0; t += 1.0 / 60) k.g.tick(t, k.out);
        check(one_way(k), "whichever way a drag goes, it and its glide go one way");
        if (deg == 45 || deg == 135) check(k.scrolled().x == 0.0f, "a slanted one goes up or down");
    }
    check(h.all<MouseDown>().empty(), "...and is no click");
    h.up(1.12, {110, 296});
    check(h.g.gliding(), "let go while moving, it glides");
    const float before = h.scrolled().y;
    double t = 1.12;
    int steps = 0;
    while (h.g.gliding() && steps < 1000) { t += 1.0 / 120.0; h.g.tick(t, h.out); ++steps; }
    check(!h.g.gliding() && steps < 400, "...and comes to rest");
    check(h.scrolled().y < before - 100.0f, "...further on");
    for (const auto& e : h.all<ScrollEvent>()) if (e.momentum) { check(e.precise, "a glide's steps are pixels"); break; }
}

void glide_is_the_same_at_any_refresh_rate() {
    const auto far = [](double frame) {
        Hand h;
        h.down(1.0, {0, 1000});
        for (int i = 1; i <= 10; ++i) h.move(1.0 + 0.01 * i, {0, 1000.0f - 15.0f * static_cast<float>(i)});
        h.up(1.10, {0, 850});
        double t = 1.10;
        for (int n = 0; h.g.gliding() && n < 4000; ++n) { t += frame; h.g.tick(t, h.out); }
        return h.scrolled().y;
    };
    check(std::abs(far(1.0 / 60) - far(1.0 / 120)) < 8.0f && std::abs(far(1.0 / 60) - far(1.0 / 144)) < 8.0f, "a flick goes as far at 60, 120 and 144 Hz");
}

void caught_and_rested() {
    Hand h;
    h.down(1.0, {0, 500});
    for (int i = 1; i <= 8; ++i) h.move(1.0 + 0.01 * i, {0, 500.0f - 20.0f * static_cast<float>(i)});
    h.up(1.08, {0, 340});
    h.g.tick(1.1, h.out);
    h.down(1.2, {0, 300});
    check(!h.g.gliding(), "a finger put on a glide stops it");
    h.up(1.25, {0, 300});
    check(h.all<MouseDown>().empty(), "...and is no tap on what was passing");
    {
        Hand k;
        k.down(1.0, {0, 500});
        for (int i = 1; i <= 8; ++i) k.move(1.0 + 0.01 * i, {0, 500.0f - 20.0f * static_cast<float>(i)});
        k.up(1.08, {0, 340});
        k.g.tick(1.1, k.out);
        k.down(1.2, {100, 500});
        k.out.clear();
        k.move(1.21, {102, 499});
        check(k.scrolled() == Vec2{}, "a finger that trembles on a glide it caught moves nothing");
        for (int i = 1; i <= 10; ++i) k.move(1.21 + 0.01 * i, {102.0f + 3.0f * static_cast<float>(i), 499.0f - 12.0f * static_cast<float>(i)});
        k.up(1.32, {132, 379});
        for (double t = 1.33; k.g.gliding() && t < 6.0; t += 1.0 / 60) k.g.tick(t, k.out);
        check(k.scrolled().x == 0.0f && k.scrolled().y < -116.0f, "...and scrolls on from there, not sideways");
    }

    Hand slow;
    slow.down(1.0, {0, 500});
    for (int i = 1; i <= 8; ++i) slow.move(1.0 + 0.01 * i, {0, 500.0f - 8.0f * static_cast<float>(i)});
    slow.up(1.08, {0, 436});
    for (double t = 1.09; t < 1.8; t += 1.0 / 60) slow.g.tick(t, slow.out);
    slow.down(1.8, {0, 300}); slow.up(1.85, {0, 300});
    check(slow.all<MouseDown>().size() == 1, "one that has all but stopped is no reason to lose a tap");

    Hand r;
    r.down(1.0, {0, 500});
    for (int i = 1; i <= 8; ++i) r.move(1.0 + 0.01 * i, {0, 500.0f - 20.0f * static_cast<float>(i)});
    r.up(1.5, {0, 340});
    check(!r.g.gliding(), "a finger that rested before it lifted leaves things where they are");
}

void holds() {
    Hand h;
    h.down(1.0, {80, 90});
    check(h.g.next(1.0 / 60).has_value(), "a hold is booked, not polled for");
    h.g.tick(1.0 + TouchGestures::kHold + 0.01, h.out);
    check(h.g.take_held() && !h.g.take_held(), "a hold is told once");
    h.move(1.6, {140, 90});
    h.up(1.8, {140, 90});
    const auto d = h.all<MouseDown>();
    check(d.size() == 1 && d[0].click_count == 2 && h.all<MouseUp>().size() == 1 && h.scrolled() == Vec2{}, "it is a press by words, dragged, and scrolls nothing");
    check(!h.g.next(1.0 / 60).has_value(), "at rest nothing is booked");
}

void pinches() {
    Hand h;
    h.down(1.0, {100, 100});
    h.feed(TouchInput::Kind::down, 1.02, {{100, 100}, {200, 100}}, 1);
    h.feed(TouchInput::Kind::move, 1.05, {{50, 100}, {250, 100}});
    int in = 0;
    for (const auto& e : h.all<ScrollEvent>()) in += e.mods.ctrl && e.delta.y > 0 ? 1 : -100;
    check(in >= 8 && in <= 10, "fingers twice as far apart: nine steps of zoom, no scroll");
    h.feed(TouchInput::Kind::up, 1.1, {{50, 100}, {250, 100}}, 1);
    h.move(1.12, {50, 160});
    h.up(1.2, {50, 160});
    check(h.all<MouseDown>().empty(), "the finger left behind neither clicks nor drags");
}

void interrupted() {
    Hand h;
    h.down(1.0, {10, 10});
    h.g.tick(1.5, h.out);
    h.feed(TouchInput::Kind::cancel, 1.6, {});
    check(h.all<MouseUp>().size() == 1, "a hold the system takes away is let go of");
    check(!h.g.next(1.0 / 60).has_value(), "...and nothing is left running");
    Hand d;
    d.down(1.0, {10, 100});
    d.move(1.02, {10, 60});
    d.down(1.5, {200, 300});   // (its lift was never told)
    check(!d.all<ScrollEvent>().empty() && d.all<ScrollEvent>().back().ended, "a drag whose lift never came is over at the next touch");
}

/// Through the real tree: a list, a row in it that can be pulled aside.
void finger_keeps_what_it_began_on() {
    using namespace dsl;
    ScrollState list;
    const auto tree = [&](float pulled) {
        Node n = (v(h(box() | size(200, 60)) | width(300) | height(60) | translate(pulled, 0.0f) | id_of("row"), box() | size(300, 900))
                  | scroll(list) | size(300, 400) | id_of("list")).build();
        layout::layout_tree(n, {300, 400}, layout::default_measurer());
        return n;
    };
    const auto drag = [](Vec2 d, bool ended = false, bool momentum = false) {
        return ScrollEvent{.delta = d, .position = {250, 30}, .momentum = momentum, .precise = true, .ended = ended, .touch = true};
    };
    Interaction in;
    const auto to = [&](const Node& n, const ScrollEvent& e) {
        for (const auto& g : in.handle(Event{e}, n, 0.0)) if (g.kind == Gesture::Kind::scroll) return g.node_id;
        return std::uint64_t{0};
    };
    check(to(tree(0), drag({-9, 0})) == node_id("row"), "across a list: the row's");
    check(to(tree(-120), drag({-9, 0})) == node_id("row"), "...and still, when the row has moved from under the finger");
    check(to(tree(-120), drag({0, -9})) == node_id("row"), "...and whichever way it goes now");
    check(to(tree(-120), drag({}, true)) == node_id("row"), "...to the end");
    check(to(tree(0), drag({0, -9})) == node_id("list"), "along the list: the list's");
    (void)to(tree(0), drag({}, true));
    check(to(tree(0), drag({0, -9}, false, true)) == node_id("list"), "and so is its glide");

    // a glide is over when nothing is left for it to move
    const auto spent = [&](Vec2 d) { (void)to(tree(0), drag(d, false, true)); return in.take_glide_spent(); };
    check(!spent({0, -9}), "a list with more below glides on");
    check(spent({0, 9}), "at its top, going up, it is over");
    list.offset.y = list.max_offset.y;
    check(list.max_offset.y > 0 && spent({0, -9}) && !spent({0, 9}), "at its end, going down, it is over; the other way it is not");
    check(!in.take_glide_spent(), "said once");
    (void)to(tree(0), drag({-9, 0}));
    (void)to(tree(0), drag({}, true));
    check(spent({-9, 0}), "across a row there is no glide: it went where it goes as the finger lifted");
    Node stick = (h(box() | size(60, 56) | no_glide | id_of("stick"))).build(), page = (h(box() | size(60, 56) | id_of("page"))).build();
    const auto flung = [&](Node& n) { layout::layout_tree(n, {60, 56}, layout::default_measurer()); Interaction i; ScrollEvent e = drag({0, -9}); e.position = {30, 28}; (void)i.handle(Event{e}, n, 0.0); e.momentum = true; (void)i.handle(Event{e}, n, 0.1); return i.take_glide_spent(); };
    check(flung(stick) && !flung(page), "a stick does not glide; what reads along a page does");
    Hand h;
    h.down(1.0, {0, 500});
    for (int i = 1; i <= 8; ++i) h.move(1.0 + 0.01 * i, {0, 500.0f - 20.0f * static_cast<float>(i)});
    h.up(1.08, {0, 340});
    h.g.rest();
    h.down(1.1, {0, 300}); h.up(1.15, {0, 300});
    check(h.all<MouseDown>().size() == 1, "after it the next touch is a tap");
}

void safe_areas() {
    constexpr SafeArea phone{.edges = {52, 0, 24, 0}, .keyboard = 0};
    constexpr SafeArea typing{.edges = {52, 0, 24, 0}, .keyboard = 336};
    static_assert(phone.bottom() == 24.0f && typing.bottom() == 336.0f, "whichever reaches higher, never their sum");
    static_assert(typing.all().top == 52.0f && typing.all().bottom == 336.0f);
    static_assert(SafeArea{}.all() == Insets{}, "a desktop keeps clear of nothing");
    check(ctx().safe == SafeArea{}, "a view outside a window has no bars over it");
}
}  // namespace

int main() {
    taps(); drags(); glide_is_the_same_at_any_refresh_rate(); caught_and_rested(); holds(); pinches(); interrupted(); finger_keeps_what_it_began_on(); safe_areas();
    std::printf("%s  %d checks, %d failures\n", failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
