// The touch widgets: what a finger can hit is big enough, on a small phone and
// with large text; a label is readable on what it is on; and the pieces that
// carry a gesture's meaning (swipes, the sheet, the arrow pad) settle right.

#include <mayag/mayag.hpp>
#include <mayag/platform/touch.hpp>
#include <mayag/widget/touch/all.hpp>

#include <array>
#include <cstdio>
#include <string>
#include <vector>

using namespace mayag;
using namespace mayag::dsl;

namespace {
int failures = 0, checks = 0;
void check(bool ok, const std::string& what) {
    ++checks;
    if (!ok) { ++failures; std::printf("  FAIL  %s\n", what.c_str()); }
}
struct Go {};

std::vector<Node> rows(const Ctx& c) {
    std::vector<Node> r;
    r.push_back((touch_row(c, "r1", {.title = "a title much longer than any phone is wide, and then some more", .subtitle = "/a/path/just/as/long/as/the/title/above/it",
                                     .detail = "2m", .icon = Icon::terminal, .opens = true}) | on_click(Go{})).build());
    r.push_back(touch_row(c, "r2", {.title = "short"}).build());
    return r;
}
Node screen(const Ctx& c) {
    static const ScrollState still{}, along{};   // (one each: a state knows its axis)
    static const TextEditState text{};
    std::vector<Node> body, act, in, two;
    body.push_back(touch_group(c, "Tabs", rows(c)));
    body.push_back(touch_banner(c, "banner", {.title = "A title", .body = "and more", .action = "Do it"}));
    body.push_back(touch_section(c, "a name longer than there is any room for on a phone", touch_status(c, "Not connected", c.theme.danger), {}, "section"));
    act.push_back(touch_button(c, "main", "The page's action", {.icon = Icon::plus, .wide = true}).build());
    TouchPage p{.title = "Title"};
    p.before.push_back(touch_icon(c, "back", Icon::chevron_left, "Back").build());
    p.after.push_back(touch_icon(c, "gear", Icon::settings, "Settings").build());
    in.push_back(touch_field(c, "field", text, {.label = "Name"}).build());
    two.push_back(touch_button(c, "no", "No", {.tone = TouchTone::plain}).build());
    two.push_back(touch_button(c, "yes", "Yes").build());
    static const SwipeState up{};
    std::vector<Node> all;
    all.push_back(touch_page(c, "page", still, std::move(p), std::move(body), std::move(act)));
    all.push_back(touch_sheet(c, "sheet", up, {.title = "A question"}, std::move(in), std::move(two), Go{}));
    all.push_back((v(spacer(), touch_keys(c, "keys", along, {{"esc"}, {"tab"}, {"ctrl", true}, {"|"}})) | width(pct(100)) | height(pct(100))).build());
    static const TextEditState found = [] { TextEditState s; s.insert("error"); return s; }();
    all.push_back((v(touch_find(c, "find", found, {.at = 128, .of = 1024})) | width(pct(100)) | height(pct(100)) | pad(0.0f, 12.0f)).build());
    all.push_back(touch_grip(c, "sel", 0, {100, 300}, "Start"));
    return (z(std::move(all)) | width(pct(100)) | height(pct(100))).build();
}
void targets(float wide, float text) {
    Theme t = looks::touch();
    t.font_size *= text;
    const Vec2 size{wide, 740.0f};
    Ctx c{size, 3.0f, 0.0, t, nullptr};
    c.safe = {.edges = {40, 0, 24, 0}};
    Node root = screen(c);
    layout::layout_tree(root, size, layout::default_measurer());
    const std::string at = " (" + std::to_string(static_cast<int>(wide)) + " px, text x" + std::to_string(text).substr(0, 3) + ")";
    const auto hit = [&](std::uint64_t id, const char* what) {
        const Node* n = root.find(id);
        check(n != nullptr, std::string{what} + " is on the screen" + at);
        if (n == nullptr) return;
        const Rect f = n->frame();
        check(f.size.y >= touch::kTarget - 0.01f || std::string_view{what} == "the pad", std::string{what} + " is " + std::to_string(f.size.y) + " px tall" + at);
        check(f.size.x >= 44.0f, std::string{what} + " is " + std::to_string(f.size.x) + " px wide" + at);
        check(f.origin.x >= -0.01f && f.origin.x + f.size.x <= wide + 0.01f, std::string{what} + " is inside the screen" + at);
    };
    for (const char* id : {"r1", "r2", "banner", "section", "main", "back", "gear", "field", "no", "yes"}) hit(node_id(id), id);
    for (std::size_t i = 0; i < 4; ++i) hit(node_id("keys", i), "a key");
    hit(node_id("keys", part_pad), "the pad");
    if (const Node* p = root.find(node_id("keys", part_pad)); p != nullptr)
        check(std::abs(p->frame().origin.x + p->frame().size.x * 0.5f - wide * 0.5f) < 0.6f, "the pad is in the middle: " + std::to_string(p->frame().origin.x + p->frame().size.x * 0.5f) + at);
    for (const std::size_t part : {part_dec, part_inc, part_done}) hit(node_id("find", part), "a find button");
    hit(node_id("find"), "the find field");
    hit(node_id("sel", 0), "a grip");
    const Node* grip = root.find(node_id("sel", 0));
    check(grip != nullptr && std::abs(grip->frame().origin.x + grip_edge(0) - 100.0f) < 0.01f && std::abs(grip->frame().origin.y - 300.0f) < 0.01f, "a grip hangs from where it was put" + at);
}
/// Where the middle of `id` is on the glass: its place, and all it is moved by.
bool drawn(const Node& n, std::uint64_t id, Vec2 by, Vec2& at) {
    by = by + n.style().transform.apply(Vec2{});
    if (n.style().id == id) { at = n.frame().origin + n.frame().size * 0.5f + by; return true; }
    for (const Node& k : n.children())
        if (drawn(k, id, by, at)) return true;
    return false;
}
/// A sheet that stands is pressed where it is seen (it was 40 px above that).
void sheet_pressed() {
    const Vec2 size{402, 874};
    Ctx c{size, 3.0f, 0.0, looks::touch(), nullptr};
    c.safe = {.edges = {59, 0, 34, 0}};
    static const TextEditState text{};
    static const SwipeState up{};
    std::vector<Node> in, two;
    in.push_back(touch_field(c, "field", text, {.label = "Name"}).build());
    two.push_back((touch_button(c, "no", "No", {.tone = TouchTone::plain}) | on_click(Go{})).build());
    two.push_back((touch_button(c, "yes", "Yes") | on_click(Go{})).build());
    Node root = touch_sheet(c, "sheet", up, {.title = "A question", .body = "and why"}, std::move(in), std::move(two), Go{});
    layout::layout_tree(root, size, layout::default_measurer());
    for (const char* id : {"field", "no", "yes"}) {
        Vec2 at{};
        check(drawn(root, node_id(id), {}, at), std::string{id} + " is in the sheet");
        check(Interaction::identify_control(root, at) == node_id(id), std::string{id} + " is pressed where it is seen, at " + std::to_string(at.y));
    }
    const Node* card = root.find(node_id("sheet"));
    const Node* yes = root.find(node_id("yes"));
    check(card != nullptr && std::abs(card->frame().bottom() - (size.y + kSheetSpare)) < 0.6f && yes != nullptr && std::abs(yes->frame().bottom() - (size.y - 54.0f)) < 0.6f,
          "a sheet goes on under the edge, and its buttons stand clear of it");
}
void grips() {
    GripDrag g;
    // taken 10 px right of the edge it moves and 30 below where it hangs
    g.begin({.local = {grip_edge(1) + 10.0f, 30.0f}}, 1, {100, 300});
    check((g.to({.at = {110, 330}}) - Vec2{100, 300}).length() < 0.01f, "taken anywhere, a grip does not jump");
    check((g.to({.at = {150, 250}}) - Vec2{140, 220}).length() < 0.01f, "and goes as the finger does, both ways at once");
}
void inks() {
    for (const auto accent : {rgb<0xCBA6F7>, rgb<0x8839EF>, rgb<0x1E66F5>, rgb<0xA6E3A1>, rgb<0xF9E2AF>, rgb<0x101010>, rgb<0xFFFFFF>})
        for (const Mode m : {Mode::dark, Mode::light}) {
            const Theme t = looks::touch({.accent = accent, .mode = m});
            check(contrast_ratio(t.on_accent, t.accent) >= 4.5f, "a filled button's label is readable on its accent");
            check(contrast_ratio(t.on_danger, t.danger) >= 4.5f, "and one that ends something on its red");
            const auto quiet = legible(t.readable(t.accent), t.background, 4.5f);
            check(contrast_ratio(quiet, t.surface) >= 4.5f && contrast_ratio(quiet, t.background) >= 4.5f, "a quiet one on what it lies on");
        }
}
void swipes() {
    SwipeState s;
    s.drag(-20, -88, 0);
    check(!s.release(0, -88) && s.target == 0.0f, "pulled a little and let go: shut again");
    s.put(0); s.drag(-20, -88, 0);
    check(s.release(-900, -88) && s.target == -88.0f, "the same little pull, flicked: open");
    int n = 0;
    while (s.step(1.0f / 60) && n < 200) ++n;
    check(s.at == -88.0f && n > 5 && n < 60, "...and there within a second");
    SwipeState a = {.at = 0, .target = 100}, b = a;
    for (int i = 0; i < 6; ++i) (void)a.step(1.0f / 60);
    for (int i = 0; i < 12; ++i) (void)b.step(1.0f / 120);
    check(num::abs(a.at - b.at) < 0.05f, "as far at 60 Hz as at 120");
    SwipeState sheet;
    check(!sheet_drag(sheet, {.delta = {0, 40}}) && sheet.at == 40.0f, "a sheet follows the finger down");
    check(sheet_drag(sheet, {.ended = true, .velocity = {0, 4000}}) && sheet.target == kSheetAway, "flung, it goes");
    check(!swipe_drag(s, {.delta = {0, 30}}), "a finger going up the list opens no row");
}
void pad() {
    KeyPad p;
    int x = p.steps({.delta = {5, 0}}).x + p.steps({.delta = {5, 0}}).x;
    for (int i = 0; i < 24; ++i) x += p.tick(1.0f / 60).x;
    check(x == 1, "begun, a slide is one step");
    for (int i = 0; i < 10; ++i) x += p.steps({.delta = {5, 0}}).x;
    check(x == 4, "and, the finger having stayed, one more every 16 px, however many moves");
    (void)p.steps({.ended = true});
    check(p.steps({.delta = {5, 0}}).x == 0, "a new slide starts from nothing");
    // out to the right and there it stays
    const auto drag = [](Vec2 d, Vec2 at) { return Scrolled{.delta = d, .at = at}; };
    const auto rest = [](KeyPad& k, float s) { KeyPad::Steps n; for (float t = 0.0f; t < s; t += 1.0f / 60) { const auto a = k.tick(1.0f / 60); n.x += a.x; n.y += a.y; } return n; };
    KeyPad q;
    (void)q.steps(drag({10, 0}, {110, 100}));
    check(rest(q, 1.0f).x == 0, "near where it came down, a resting finger moves nothing");
    (void)q.steps(drag({}, {146, 100}));
    check(!q.running() && rest(q, 0.1f).x == 0, "farther out it waits a moment: a quick slide is only that");
    (void)rest(q, 0.3f);
    const int just = rest(q, 1.0f).x;
    check(q.running() && just >= 8 && just <= 16, "and then goes on, slowly: " + std::to_string(just) + " a second");
    // pushed farther in small moves, as a thumb does: it never pauses, and never slows
    int least = 99, was = 0;
    for (int i = 0; i < 40; ++i) {
        check(q.steps(drag({}, {146.0f + static_cast<float>(i), 100})) == KeyPad::Steps{}, "moving the stick is no step of its own");
        was += rest(q, 0.05f).x;
        if (i % 4 == 3) { least = std::min(least, was); was = 0; }
    }
    check(least >= 1, "no fifth of a second without a step while it is pushed: " + std::to_string(least));
    (void)q.steps(drag({}, {260, 100}));
    const int most = rest(q, 1.0f).x;
    check(most > 5 * just && most <= 84, "all the way out it flies: " + std::to_string(most) + " a second");
    // the middle came along: the way back is no longer than the stick is
    (void)q.steps(drag({}, {190, 100}));
    check(rest(q, 0.5f).x == 0 && !q.running(), "brought back, it stops");
    (void)q.steps(drag({}, {120, 100}));
    check(rest(q, 1.0f).x < -5, "and past the middle it goes the other way");
    // a corner, with the drag's own axis still along x
    (void)q.steps({.ended = true});
    (void)q.steps(drag({10, 0}, {110, 100}));
    (void)q.steps(drag({}, {150, 100}));
    (void)rest(q, 0.5f);
    (void)q.steps(drag({}, {150, 180}));
    const auto down = rest(q, 1.0f);
    check(down.x == 0 && down.y > 10 && down.y <= 31, "it turns down without being lifted, at a pace for lines: " + std::to_string(down.y));
    (void)q.steps({.ended = true});
    check(!q.held && rest(q, 1.0f).x == 0 && q.lean() == Vec2{}, "lifted, it is over");
    // a side: tapped, held
    check(pad_side({22, 4}) == PadSteps{1, 0} && pad_side({-22, -6}) == PadSteps{-1, 0} && pad_side({5, -18}) == PadSteps{0, -1} && pad_side({-6, 18}) == PadSteps{0, 1} && pad_side({3, 3}) == PadSteps{}, "its sides, and its middle");
    check(q.press({60, 20}, {-1, 0}) == KeyPad::Steps{-1, 0} && rest(q, 1.0f).x <= -8, "held on a side, it goes that way at once and on");
    const int pushed = q.made;
    check(pushed >= 9 && q.way == PadSteps{-1, 0}, "and counts");
    // one press is one arrow, however the finger does it
    const Vec2 glass{576, 576};
    const auto pressed = [&](Vec2 by, PadSteps side, int moves = 3) {
        KeyPad k;
        const PadFrom from{side, glass};
        PadSteps n;
        const auto add = [&](PadSteps s) { n.x += s.x; n.y += s.y; };
        for (int i = 1; i <= moves; ++i) { add(k.steps(drag(by / static_cast<float>(moves), Vec2{538, 500} + by * (static_cast<float>(i) / static_cast<float>(moves))), kPadStep, from)); add(k.tick(1.0f / 60)); }
        add(k.steps({.ended = true}, kPadStep, from));
        check(!k.held, "let go, it is over");
        return n;
    };
    check(pressed({0, -10}, {}) == PadSteps{0, -1} && pressed({9, 1}, {}) == PadSteps{1, 0} && pressed({-14, 3}, {0, 1}) == PadSteps{-1, 0} && pressed({2, 18}, {1, 0}, 1) == PadSteps{0, 1}, "a flick is one arrow, the way it goes");
    check(pressed({3, 2}, {0, -1}) == PadSteps{0, -1} && pressed({0, -4}, {-1, 0}) == PadSteps{-1, 0}, "a tap that slips is the side it came down on");
    check(pressed({3, 0}, {}) == PadSteps{1, 0}, "...in the middle, the way it slipped");
    check(pressed({}, {0, 1}, 0) == PadSteps{0, 1} && pressed({}, {}, 0) == PadSteps{}, "put on something that still glides, it is a tap as well");
    check(pad_tap({5, 0}) == PadSteps{1, 0} && pad_tap({-2, -6}) == PadSteps{0, -1} && pad_tap({1, 1}) == PadSteps{} && pad_side({5, 0}) == PadSteps{}, "a tap near the middle is an arrow, a hold there is not");
    // at the right edge there are 30 px to go that way: as far as it goes is far out
    KeyPad r;
    const PadFrom corner{{}, glass};
    (void)r.steps(drag({2, 0}, {548, 500}), kPadStep, corner);
    (void)r.steps(drag({}, {572, 500}), kPadStep, corner);
    (void)rest(r, 1.0f);
    const int edge = rest(r, 1.0f).x;
    check(r.running() && edge > 40, "at the edge of the glass it runs too, and fast: " + std::to_string(edge) + " a second");
    (void)r.steps(drag({}, {550, 500}), kPadStep, corner);
    check(rest(r, 0.5f).x == 0 && !r.running(), "and stops when brought back");
    (void)r.steps({.ended = true});
    // a slow slide is as many as the finger makes, and none of its own
    KeyPad w;
    int made = 0;
    for (int i = 1; i <= 60; ++i) made += w.steps(drag({-2, 0}, {538.0f - 2.0f * static_cast<float>(i), 500}), kPadStep, corner).x + w.tick(1.0f / 60).x;
    check(made == -6 && !w.running(), "120 px in a second: its first, and then by the finger alone: " + std::to_string(made));
    // a thumb's swipe, as the glass tells it: one arrow, however far and however fast
    for (const float far : {20.0f, 50.0f, 80.0f, 120.0f, 180.0f})
        for (const float s : {0.08f, 0.15f, 0.25f, 0.4f})
            for (const float hz : {60.0f, 120.0f, 240.0f})
                for (const float bend : {0.0f, far * 0.35f}) {
                    platform::TouchGestures fingers;
                    KeyPad k;
                    PadSteps n;
                    std::vector<Event> out;
                    const auto add = [&](PadSteps a) { n.x += a.x; n.y += a.y; };
                    const auto touch = [&](platform::TouchInput::Kind kind, float u) {
                        const float e = u * u * (3.0f - 2.0f * u);
                        platform::TouchInput in{.kind = kind, .id = 1, .time = static_cast<double>(u * s), .count = 1};
                        in.points[0] = {1, {205.0f + bend * e * e, 830.0f - far * e}};
                        fingers.feed(in, out);
                        for (const Event& ev : out)
                            if (const auto* m = std::get_if<ScrollEvent>(&ev)) add(k.steps({.delta = m->delta, .ended = m->ended, .momentum = m->momentum, .at = m->at}, kPadStep, {{}, {411, 914}}));
                        out.clear();
                    };
                    touch(platform::TouchInput::Kind::down, 0.0f);
                    float frame = 1.0f / 90;
                    for (float t = 1.0f / hz; t < s; t += 1.0f / hz) {
                        for (; frame < t; frame += 1.0f / 90) add(k.tick(1.0f / 90));
                        touch(platform::TouchInput::Kind::move, t / s);
                    }
                    touch(platform::TouchInput::Kind::up, 1.0f);
                    check(n == PadSteps{0, -1}, "a swipe of " + std::to_string(static_cast<int>(far)) + " px in " + std::to_string(static_cast<int>(s * 1000)) + " ms is one arrow up, not " + std::to_string(-n.y) + " and " + std::to_string(n.x));
                }
    for (const auto how : {platform::TouchInput::Kind::up, platform::TouchInput::Kind::cancel}) {
        platform::TouchGestures fingers;
        std::vector<Event> out;
        fingers.feed({.kind = platform::TouchInput::Kind::down, .id = 1, .points = {{{1, {205, 830}}}}, .count = 1}, out);
        fingers.tick(0.5, out);
        fingers.feed({.kind = how, .id = 1, .time = 0.6, .points = {{{1, {205, 830}}}}, .count = 1}, out);
        const auto* let = out.empty() ? nullptr : std::get_if<MouseUp>(&out.back());
        check(let != nullptr && let->cancelled == (how == platform::TouchInput::Kind::cancel), "a hold the system takes away was not let go of");
    }
    // the same, and the finger stays there: it goes on soon
    KeyPad stay;
    for (int i = 1; i <= 6; ++i) { (void)stay.steps(drag({0, -12}, {205, 830.0f - 12.0f * static_cast<float>(i)})); (void)stay.tick(1.0f / 60); }
    check(rest(stay, 0.1f) == PadSteps{} && rest(stay, 0.5f).y <= -2 && stay.running(), "swiped out and kept there, it goes on by itself");
    // the whole height of the bar is the pad's, and the margin beside it
    const Theme t = looks::touch();
    const Ctx c{{360, 640}, 3.0f, 0.0, t, nullptr};
    for (const auto at : {TouchKeys::Pad::left, TouchKeys::Pad::middle, TouchKeys::Pad::right}) {
        const TouchKeys as{.pad = at};
        Node bar = touch_keys(c, "k", ScrollState{}, std::vector<TouchKey>(4, TouchKey{"x"}), as);
        layout::layout_tree(bar, {360, as.height(true)}, layout::default_measurer());
        const Node& n = *bar.find(node_id("k", part_pad));
        const Rect is = n.frame(), seen = n.children().front().frame();
        check(is.size.y == as.height(true) && (at != TouchKeys::Pad::right || is.right() == 360.0f) && (at != TouchKeys::Pad::left || is.origin.x == 0.0f), "its target goes to the edges");
        check((seen.origin + seen.size * 0.5f - is.origin - as.middle(true)).length() < 0.6f, "and its middle is that of what is seen");
    }
}
/// How things come and go.
const ScrollState& list_at_rest() { static const ScrollState s; return s; }
void presence() {
    Presence p;
    p.go(true);
    float last = 0.0f, most = 0.0f, first = 0.0f;
    int n = 0;
    bool back = false;
    while (p.step(1.0f / 60) && n < 200) { const float d = p.at - last; if (n == 0) first = d; most = std::max(most, d); back = back || d < 0.0f; last = p.at; ++n; }
    check(p.settled() && n > 15 && n < 36 && !back, "it comes in about half a second at the most, never past where it goes: " + std::to_string(n) + " frames");
    check(first < most * 0.6f, "and starts softly: " + std::to_string(first) + " of " + std::to_string(most));
    // the same whatever the display's rate
    Presence a, b;
    a.go(true); b.go(true);
    for (int i = 0; i < 6; ++i) (void)a.step(1.0f / 60);
    for (int i = 0; i < 12; ++i) (void)b.step(1.0f / 120);
    check(std::abs(a.at - b.at) < 0.001f, "60 Hz and 120 Hz are at the same place");
    // turned around on its way it does not jump: it goes on a little, and comes back
    const float at = a.at;
    a.go(false);
    (void)a.step(1.0f / 120);
    check(std::abs(a.at - at) < 0.06f && a.at >= at, "turned around it keeps its speed");
    a.hold(0.8f);
    check(!a.moving() && !a.settled() && !a.step(0.1f), "held, it is where the finger is");
    a.go(false);
    for (int i = 0; i < 200 && a.step(1.0f / 60); ++i) {}
    check(a.gone(), "let go, it leaves");
    // a card that becomes the screen: it begins as the card and ends as the screen
    const Theme t = looks::touch();
    const auto frame = [&](float at_) {
        Node whole = (v(box() | size(360, 100) | id_of("head"), box() | width(pct(100)) | grow() | id_of("body")) | width(pct(100)) | height(pct(100))).build();
        Node n_ = (v(node(touch_grow((box() | size(360, 800)).build(), std::move(whole), at_, {.from = {{180, 300}, {160, 150}}, .screen = {360, 800}, .corner = 20, .head = 100}))) | size(360, 800)).build();
        layout::layout_tree(n_, {360, 800}, layout::default_measurer());
        return n_.children().front().children().back().frame();
    };
    const Rect small = frame(0.0f), big = frame(1.0f);
    check(std::abs(small.origin.x - 180) < 0.1f && std::abs(small.size.x - 160) < 0.1f && std::abs(small.size.y - 150) < 0.1f, "at first it is the card");
    check(std::abs(big.origin.x) < 0.1f && std::abs(big.size.y - 800) < 0.1f, "at last the screen");
    for (const bool lit : {false, true}) {
        Node whole = (v(box() | size(360, 100)) | width(pct(100)) | height(pct(100)) | bg(colors::white)).build();
        if (lit) whole = z(std::move(whole), box() | width(pct(100)) | height(pct(100))).build();
        const Node n_ = touch_grow((box() | size(360, 800)).build(), std::move(whole), 0.5f, {.from = {{180, 300}, {160, 150}}, .screen = {360, 800}, .corner = 20});
        const Node& card = n_.children().back();
        const Node& in_ = card.children().front().children().front();
        check(card.style().fill.color == colors::white && card.style().fill.visible() && card.style().corners.tl > 10.0f, "on its way the card has corners, and the ground in them is its own");
        check(!in_.style().fill.visible() && !(lit && in_.children().front().style().fill.visible()), "...and nobody's square one lies over it");
    }
    // painted at rest and moved is where it would have been painted
    const Ctx cc{{400, 400}, 1.0f, 0.0, t, nullptr};
    const auto ink = [&](bool moving) {
        auto inner = v(box() | size(100, 60) | radius(12) | bg(colors::white) | border(4.0f, colors::black), Node(icon(cc, Icon::chevron_left, 40.0f, colors::white)), Node(icon(cc, Icon::search, 40.0f, colors::white)), Node(icon(cc, Icon::palette, 40.0f, colors::white))) | size(200, 200) | absolute(0.0f, 0.0f) | transform(Affine::translation({30, 20}) * Affine::scaling({0.5f, 0.5f}));
        Node n_ = moving ? z(std::move(inner) | moves).build() : z(std::move(inner)).build();
        n_.style().layout.width = px(400); n_.style().layout.height = px(400);
        layout::layout_tree(n_, {400, 400}, layout::default_measurer());
        DrawList dl;
        dl.push_clip({{0, 0}, {110, 400}});
        render::paint(n_, dl, {});
        std::vector<float> all;
        for (const auto& i : dl.instances()) for (const float x : {static_cast<float>(i.kind), i.rect.x, i.rect.y, i.rect.z, i.rect.w, i.radii.x, i.params.x, i.axis.x, i.axis.y, i.axis.z, i.axis.w}) all.push_back(x);
        for (const auto& part : dl.batches()) for (const float x : {part.clip.origin.x, part.clip.size.x}) all.push_back(x);
        return all;
    };
    const auto there = ink(false), moved = ink(true);
    bool same = there.size() == moved.size() && !there.empty();
    for (std::size_t i = 0; same && i < there.size(); ++i) same = std::abs(there[i] - moved[i]) < 0.01f;
    check(same, "what moves is the same picture, scaled: " + std::to_string(there.size()) + " and " + std::to_string(moved.size()) + " numbers");
    // ...and so is what moves within it: the hot one of a ring that comes in
    const auto twice = [&](bool moving) {
        auto inner = v(box() | size(60, 40) | radius(9) | bg(colors::white) | border(2.0f, colors::black), Node(icon(cc, Icon::search, 40.0f, colors::white))) | size(100, 100) | absolute(20.0f, 20.0f) | scale(1.25f);
        Node in_ = moving ? z(std::move(inner) | moves).build() : z(std::move(inner)).build();
        auto outer = v(std::move(in_)) | size(200, 200) | absolute(0.0f, 0.0f) | transform(Affine::translation({30, 20}) * Affine::scaling({0.5f, 0.5f}));
        Node n_ = moving ? z(std::move(outer) | moves).build() : z(std::move(outer)).build();
        n_.style().layout.width = px(400); n_.style().layout.height = px(400);
        layout::layout_tree(n_, {400, 400}, layout::default_measurer());
        DrawList dl;
        render::paint(n_, dl, {});
        std::vector<float> all;
        for (const auto& i : dl.instances()) for (const float x : {static_cast<float>(i.kind), i.rect.x, i.rect.y, i.rect.z, i.rect.w, i.radii.x, i.params.x}) all.push_back(x);
        return all;
    };
    const auto flat = twice(false), deep = twice(true);
    same = flat.size() == deep.size() && !flat.empty();
    for (std::size_t i = 0; same && i < flat.size(); ++i) same = std::abs(flat[i] - deep[i]) < 0.01f;
    check(same, "a move within a move is the same picture");
}
/// What starts at a tap starts at once, and what lands has some weight.
void pushes() {
    Presence soft, quick;
    soft.go(true); quick.go(true, 7.0f); quick.go(true, 7.0f);
    check(quick.velocity == 7.0f, "told twice, it is pushed once");
    (void)soft.step(1.0f / 60); (void)quick.step(1.0f / 60);
    check(quick.at > 2.0f * soft.at && quick.at < 0.3f, "pushed, its first frame is seen: " + std::to_string(quick.at) + " and not " + std::to_string(soft.at));
    float most = 0.0f;
    for (int i = 0; i < 200 && quick.step(1.0f / 60); ++i) most = std::max(most, quick.at);
    check(quick.settled() && most <= 1.0f, "and it goes past nothing");
    Presence land;
    land.put(true); land.go(false, 7.0f);
    float least = 1.0f;
    int n = 0;
    for (; n < 200 && land.step(1.0f / 60, 1.0f, 0.26f); ++n) least = std::min(least, land.at);
    check(land.gone() && n < 60 && least < -0.01f && least > -0.06f, "with a bounce it falls a little past, and rests within the second: " + std::to_string(least) + ", " + std::to_string(n) + " frames");
    Presence a, b;
    a.go(true, 7.0f); b.go(true, 7.0f);
    for (int i = 0; i < 9; ++i) (void)a.step(1.0f / 60, 1.0f, 0.3f);
    for (int i = 0; i < 18; ++i) (void)b.step(1.0f / 120, 1.0f, 0.3f);
    check(std::abs(a.at - b.at) < 0.001f, "a bounce is the same at 60 Hz and at 120");
    SwipeState sheet;
    sheet.put(kSheetAway); sheet.go(0.0f, 9.0f);
    float up = 0.0f;
    for (int i = 0; i < 200 && sheet.step(1.0f / 60, 420.0f, 0.24f); ++i) up = std::min(up, sheet.at);
    check(sheet.at == 0.0f && up < -2.0f && up > -kSheetSpare, "a sheet comes up past its place by less than it has to spare: " + std::to_string(up));
}
/// One goes, the rest close up; one comes, and grows in.
void gliding() {
    const Theme t = looks::touch();
    const Ctx c{{360, 800}, 3.0f, 0.0, t, nullptr};
    StyleMotion m;
    struct Seen { float x, y, scale, opacity; };
    const auto frame = [&](std::vector<std::string> ids, std::string_view of, float wide = 360.0f, float above = 0.0f) {
        std::vector<Node> tiles, in;
        for (const std::string& id : ids) tiles.push_back(touch_tile_new(c, id, id, {150, 100}).build());
        in.push_back(touch_tiles(c, 2, std::move(tiles)));
        ScrollState list;
        list.offset.y = above;
        Node root = (v(touch_section(c, "one", (box() | size(1, 1)).build(), std::move(in)), box() | size(10, 3000) | shrink(0.0f)) | scroll(list) | size(wide, 800) | id_of("list")).build();
        cascade_static(root, t, {wide, 800});
        layout::layout_tree(root, {wide, 800}, layout::default_measurer());
        m.apply(root, 1.0 / 60);
        const Node* n = std::as_const(root).find(node_id(of));
        return n == nullptr ? Seen{} : Seen{n->style().transform.tx, n->style().transform.ty, n->style().transform.a, n->style().opacity};
    };
    const auto still = [](const Seen& s) { return s.x == 0.0f && s.y == 0.0f && s.scale == 1.0f && s.opacity == 1.0f; };
    check(still(frame({"a", "b", "c"}, "a")) && !m.animating(), "a page that has just come stands still");
    check(still(frame({"a", "b", "c"}, "c", 360.0f, 240.0f)) && !m.animating(), "scrolled, nothing on it glides");
    const Seen b0 = frame({"b", "c"}, "b");   // (a is ended)
    check(m.animating() && b0.x > 120.0f && b0.x < 163.0f && b0.y == 0.0f, "one goes: the next sets out from where it was: " + std::to_string(b0.x));
    const Seen c0 = frame({"b", "c"}, "c");
    check(c0.x < 0.0f && c0.y > 0.0f, "the first of a row goes up to the end of the one above");
    int n = 0;
    float past = 0.0f;
    while (m.animating() && n < 200) { past = std::min(past, frame({"b", "c"}, "b").x); ++n; }
    check(n > 8 && n < 60 && past > -8.0f && still(frame({"b", "c"}, "b")), "and is there within the second: " + std::to_string(n) + " frames");
    const Seen d0 = frame({"b", "c", "d"}, "d");
    check(m.animating() && d0.scale < 0.9f && d0.opacity < 0.5f, "a new one grows in");
    float big = 0.0f;
    for (n = 0; m.animating() && n < 200; ++n) big = std::max(big, frame({"b", "c", "d"}, "d").scale);
    check(n < 60 && big > 1.001f && big < 1.05f && still(frame({"b", "c", "d"}, "d")), "past its size by a little, and rests: " + std::to_string(big));
    (void)frame({"b", "c", "d"}, "d", 500.0f);
    check(!m.animating(), "a screen that is turned lays all out anew: nothing glides");
    m.set_pace(0.0f);
    check(still(frame({"c", "d"}, "c", 500.0f)) && !m.animating(), "and where nothing is to move, nothing does");
    // a page's rows come after it
    std::vector<Node> rows;
    for (const char* id : {"r1", "r2", "r3"}) rows.push_back((box() | size(100, 40) | id_of(id)).build());
    const Node page = touch_page(c, "page", list_at_rest(), {.title = "Page", .large = false, .there = 0.5f}, std::move(rows));
    const auto off = [&](const char* id) { return page.find(node_id(id))->style().transform.tx; };
    check(off("r1") > 0.0f && off("r2") > off("r1") && off("r3") > off("r2"), "each a little after the one above");
}
/// A list pulled past its end gives, is drawn so, and comes back.
void past_the_end() {
    for (const bool gives : {true, false}) {
        ScrollState s;
        s.overscroll = gives;
        const auto lay = [&] {
            Node n = (v(box() | size(100, 900) | shrink(0.0f) | id_of("in")) | scroll(s) | size(100, 300)).build();
            layout::layout_tree(n, {100, 300}, layout::default_measurer());
            return n.find(node_id("in"))->frame().origin.y;
        };
        (void)lay();
        for (int i = 0; i < 10; ++i) s.scroll_by({0.0f, 20.0f});
        const float pulled = lay();
        check(gives ? pulled > 20.0f && pulled < 110.0f : pulled == 0.0f, "pulled down at its top it is " + std::to_string(pulled) + " px lower");
        int n = 0;
        while (gives && s.step(1.0f / 60) && n < 200) { (void)lay(); ++n; }
        check(std::abs(lay()) < 0.6f && n < 60, "and it is back in " + std::to_string(n) + " frames");
        s.scroll_by({0.0f, -5000.0f});
        (void)lay();
        while (gives && s.step(1.0f / 60)) (void)lay();
        check(std::abs(s.offset.y - 600.0f) < 0.6f, "at its foot as well");
    }
}
/// The scrollbar: its thumb is under the finger all the way, whatever its length.
void scrollbars() {
    const Theme t = looks::touch();
    const Ctx c{{360, 640}, 3.0f, 0.0, t, nullptr};
    for (const float part : {0.9f, 0.3f, 0.01f, 0.0001f}) {
        for (const float at : {0.0f, 0.2f, 0.77f, 1.0f}) {
            const BarSpan b = BarSpan::of(600.0f, at, part);
            check(b.tall >= BarSpan::kLeast && b.y >= BarSpan::kEnds - 0.01f && b.y + b.tall <= 600.0f - BarSpan::kEnds + 0.01f, "a thumb is found by a finger, and stays on its track");
            check(std::abs(b.at(b.y) - at) < 0.001f, "where it is says how far one has read");
            Node n = (z(node(touch_scrollbar(c, "bar", {.room = {360, 600}, .at = at, .part = part, .grown = 1.0f, .says = "make"}))) | size(360, 600)).build();
            layout::layout_tree(n, {360, 600}, layout::default_measurer());
            const Node* hold = n.find(node_id("bar"));
            check(hold != nullptr && hold->frame().size.x >= 36.0f && hold->frame().size.y >= 48.0f && std::abs(hold->frame().origin.y + BarSpan::kReach - b.y) < 0.01f, "it can be taken hold of, where it is seen");
        }
        // taken 20 px under its top and pulled 100 px up: it is 100 px higher
        const BarSpan b = BarSpan::of(600.0f, 0.9f, part);
        const float to = b.at(b.y + 20.0f - 100.0f - 20.0f);
        check(b.tall > 400.0f || std::abs(BarSpan::of(600.0f, to, part).y - (b.y - 100.0f)) < 0.05f, "it goes as far as the finger does");
    }
    Node faded = (z(node(touch_scrollbar(c, "bar", {.room = {360, 600}, .at = 0.5f, .part = 0.1f, .lit = 0.1f}))) | size(360, 600)).build();
    check(faded.find(node_id("bar")) == nullptr, "gone, it takes no finger");
}
void ring() {
    // fourteen keys around a pad in the middle: the first six are the ones in view
    {
        const Theme t = looks::touch();
        const Ctx c{{360, 640}, 3.0f, 0.0, t, nullptr};
        for (const std::size_t n : {std::size_t{1}, std::size_t{4}, std::size_t{6}, std::size_t{7}, std::size_t{8}, std::size_t{9}, std::size_t{14}}) {
            const std::vector<TouchKey> caps(n, TouchKey{"x"});
            const ScrollState none{};
            Node bar = touch_keys(c, "k", none, caps);
            layout::layout_tree(bar, {360, 60}, layout::default_measurer());
            const float pad_at = bar.find(node_id("k", part_pad))->frame().origin.x;
            std::size_t there = 0;
            for (std::size_t i = 0; i < n; ++i) there += bar.find(node_id("k", i)) != nullptr ? 1 : 0;
            check(there == n, "every one of " + std::to_string(n) + " keys is there once");
            if (n < 7) continue;
            for (std::size_t i = 0; i < 6; ++i) {
                const float x = bar.find(node_id("k", i))->frame().origin.x;
                check(i < 3 ? x < pad_at : x > pad_at && x < 340.0f, "key " + std::to_string(i) + " of " + std::to_string(n) + " is beside the pad: " + std::to_string(x));
            }
        }
        const ScrollState near{}, far{};
        Node both = touch_keys(c, "k", near, std::vector<TouchKey>(14, TouchKey{"x"}), {.far = &far});
        layout::layout_tree(both, {360, 60}, layout::default_measurer());
        check(near.max_offset.x > 40.0f && far.max_offset.x > 40.0f && std::abs(near.viewport.x - far.viewport.x) < 0.6f, "either half scrolls by itself: " + std::to_string(near.max_offset.x) + ", " + std::to_string(far.max_offset.x));
    }
    RingState r;
    r.begin({380, 800});
    check(r.pick(8) == -1, "a finger that has not moved has chosen nothing");
    const Vec2 to[] = {{0, -60}, {42, -42}, {60, 0}, {42, 42}, {0, 60}, {-42, 42}, {-60, 0}, {-42, -42}};
    for (int i = 0; i < 8; ++i) { r.move(Vec2{380, 800} + to[i]); check(r.pick(8) == i, "direction " + std::to_string(i) + ", clockwise from the top"); }
    r.move({380 - 4, 800 - 60});
    check(r.pick(8) == 0, "a little left of the top is the top");
    r.move({380 + 10, 800 - 10});
    check(r.pick(8) == -1 && r.pick(0) == -1, "back in the middle: nothing again");
    r.end();
    int n = 0;
    for (r.shown = 1.0f; r.moving() && n < 200; ++n) r.step(1.0f / 60);
    check(!r.seen() && n < 40, "let go, it is gone soon");
    // wherever it is held, all of it is on the glass
    const Theme t = looks::touch();
    Ctx c{{320, 640}, 3.0f, 0.0, t, nullptr};
    for (const Vec2 at : {Vec2{4, 630}, Vec2{316, 630}, Vec2{160, 20}, Vec2{316, 4}}) {
        RingState s;
        s.begin(at);
        s.shown = 1.0f;
        Node root = touch_ring(c, "ring", s, std::vector<RingItem>(8, RingItem{.cap = "x", .says = "x"}));
        layout::layout_tree(root, c.size, layout::default_measurer());
        const Rect f = root.children().back().frame();
        check(f.origin.x >= 0 && f.origin.y >= 0 && f.origin.x + f.size.x <= 320.01f && f.origin.y + f.size.y <= 640.01f, "the ring is whole on the screen");
    }
}
void studio() {
    const Vec2 z{412, 915};
    const SafeArea safe{.edges = {52, 0, 24, 0}};
    for (const Rect part : {Rect{{0, 0}, z}, Rect{{0, 780}, {412, 135}}, Rect{{0, 52}, {412, 56}}, Rect{{0, 400}, {412, 200}}}) {
        StudioState s;
        s.enter(part, z);
        check(s.app_at({100, 200}, z, safe).x == 100.0f && s.app_at({100, 200}, z, safe).y == 200.0f, "as it opens the app is where it was");
        int n = 0;
        for (; s.moving(z, safe) && n < 400; ++n) s.step(1.0f / 60, z, safe);
        check(n < 90, "the camera is there within a second and a half");
        const auto on = StudioState::stage(z, safe);
        const Vec2 up = s.app_at({on.middle.x, on.middle.y - on.size.y * 0.5f}, z, safe), low = s.app_at({on.middle.x, on.middle.y + on.size.y * 0.5f}, z, safe);
        check(up.y <= part.origin.y + 1.0f && low.y >= part.origin.y + part.size.y - 1.0f, "all of the part is on the stage");
        s.leave();
        for (n = 0; s.seen() && n < 400; ++n) s.step(1.0f / 60, z, safe);
        check(n < 90, "...and back");
        s.enter(part, z);
        s.step(1.0f / 60, z, safe, 0.0f);
        check(!s.moving(z, safe), "with no motion it is there at once");
    }
}
/// Further up in a terminal: the newest lines at the foot, the command at the head.
void reading(float wide, float tall, int rows) {
    const Theme t = looks::touch();
    Ctx c{{wide, tall}, 3.0f, 0.0, t, nullptr};
    TermGrid g;
    g.rows = rows;
    g.cols = 20;
    g.lines.resize(static_cast<std::size_t>(rows));
    const TermBox b{.size = {wide, tall}, .cell_w = 8.0f, .cell_h = 16.0f, .font_size = 13.0f};
    const std::string at = " (" + std::to_string(static_cast<int>(wide)) + " px, " + std::to_string(rows) + " lines)";
    const auto laid = [&](std::vector<Node> in) { Node root = (z(std::move(in)) | width(wide) | height(tall)).build(); layout::layout_tree(root, c.size, layout::default_measurer()); return root; };
    for (const std::int64_t fresh : {0, 12, 4'000'000}) {
        float foot = -1.0f;
        const Node root = laid(touch_live(c, "live", b, {.grid = &g, .rows = rows, .ease = 1.0f, .fresh = fresh}, &foot));
        const Node* n = root.find(node_id("live"));
        check(n != nullptr && n->children().size() == 1, "the newest lines are there with " + std::to_string(fresh) + " new" + at);
        if (n == nullptr) return;
        check(std::abs(n->frame().origin.y - (tall - foot)) < 0.01f && foot >= static_cast<float>(rows) * 16.0f && n->frame().size.y >= touch::kTarget, "...at the foot, all of them, and a thumb finds them" + at);
    }
    float foot = -1.0f;
    check(touch_live(c, "live", b, {.grid = &g, .rows = rows, .ease = 0.0f}, &foot).empty() && foot == 0.0f, "out of view they are nothing, and take nothing" + at);
    check(touch_live(c, "live", b, {.rows = rows, .ease = 1.0f}).empty(), "no lines, no leaf" + at);
    for (const CommandState s : {CommandState::running, CommandState::ok, CommandState::failed}) {
        const Node root = laid(std::vector<Node>(1, touch_command(c, "command", b, {}, {.line = std::string(300, 'x'), .time = "41s", .state = s, .exit_code = 2, .through = 7.0f, .ease = 1.0f})));
        const Node* n = root.find(node_id("command"));
        check(n != nullptr && n->frame().size.y >= 44.0f - 0.01f && std::abs(n->frame().origin.y) <= 1.01f, "the command is at the head" + at);
        if (n == nullptr) return;
        bool in = true;
        const auto look = [&](auto&& self, const Node& x) -> void { for (const Node& k : x.children()) { in = in && k.frame().origin.x >= -1.01f && k.frame().origin.x + k.frame().size.x <= wide + 1.01f; self(self, k); } };
        look(look, *n);
        check(in, "a line of any length, and any part of it read, stays on the screen" + at);
    }
    check(touch_leaf::few(7) == "7" && touch_leaf::few(12'345) == "12k" && touch_leaf::few(4'000'000) == "4M", "many lines are said shortly");
}
/// A square screen, and a phone on its side.
void low() {
    const SafeArea safe{.edges = {53, 0, 24, 0}};
    check(!StudioState::beside({412, 915}) && !StudioState::beside({320, 740}) && StudioState::beside({576, 576}) && StudioState::beside({915, 412}), "the settings stand beside the app where there is no height for them under it");
    for (const Vec2 z : {Vec2{576, 576}, Vec2{915, 412}}) {
        const std::string at = " (" + std::to_string(static_cast<int>(z.x)) + " by " + std::to_string(static_cast<int>(z.y)) + ")";
        const auto on = StudioState::stage(z, safe);
        check(on.middle.x + on.size.x * 0.5f <= z.x - StudioState::drawer(z), "the stage is clear of them" + at);
        StudioState s;
        s.enter({{0, 0}, z}, z);
        for (int n = 0; s.moving(z, safe) && n < 400; ++n) s.step(1.0f / 60, z, safe);
        const Vec2 a = s.app_at({on.middle.x - on.size.x * 0.5f, on.middle.y}, z, safe), b = s.app_at({on.middle.x + on.size.x * 0.5f, on.middle.y}, z, safe);
        check(a.x <= 1.0f && b.x >= z.x - 1.0f, "all of the app is on it" + at);
        s.look({{0, z.y - 80.0f}, {z.x, 80.0f}});
        for (int n = 0; s.moving(z, safe) && n < 400; ++n) s.step(1.0f / 60, z, safe);
        check(s.zoom >= 0.6f && s.app_at({on.middle.x - on.size.x * 0.5f, on.middle.y}, z, safe).x < 1.0f, "a row of it is large enough to judge, from where it begins" + at);
        // a page: its title is in the bar, and what is filled in is not under the button
        for (const float keys : {0.0f, 380.0f}) {
            if (keys > z.y * 0.7f) continue;
            Ctx c{z, 2.5f, 0.0, looks::touch(), nullptr};
            c.safe = safe;
            c.safe.keyboard = keys;
            static const ScrollState still{};
            static const TextEditState text{};
            std::vector<Node> body, act;
            body.push_back(touch_field(c, "field", text, {.label = "Address"}).build());
            act.push_back(touch_button(c, "main", "Connect", {.wide = true}).build());
            Node root = touch_page(c, "page", still, {.title = "Add a computer"}, std::move(body), std::move(act));
            layout::layout_tree(root, z, layout::default_measurer());
            const Node *field = root.find(node_id("field")), *button = root.find(node_id("main"));
            check(field != nullptr && button != nullptr && field->frame().origin.y + field->frame().size.y <= button->frame().origin.y + 0.01f, "the button is under the field, not on it, with " + std::to_string(static_cast<int>(keys)) + " px of keyboard" + at);
        }
    }
}
void tuning(float wide) {
    static const ScrollState still{}, along{};
    const Theme t = looks::touch();
    Ctx c{{wide, 740}, 3.0f, 0.0, t, nullptr};
    static constexpr std::array<std::string_view, 3> names{"One", "Two", "Three"};
    const std::vector<TouchChip> chips(7, TouchChip{.cap = "esc"});
    const std::array<Color<Srgb>, 6> colours{};
    std::vector<Node> rows;
    rows.push_back(touch_slider(c, "slider", {.name = "Size", .value = "13 px", .at = 0.0f}));
    rows.push_back(touch_hue(c, "hue", 359.0f));
    rows.push_back(touch_switch(c, "switch", {.name = "On", .says = "a line that is long enough that it has to be broken on a small phone"}).build());
    rows.push_back(touch_choice(c, "choice", "Which", names, 1));
    rows.push_back(touch_swatches(c, "swatch", colours, 0));
    rows.push_back(touch_chips(c, "chip", chips, 5));
    StudioState s;
    s.open = true;
    s.shown = 1.0f;
    Node root = touch_studio(c, "studio", (box() | width(pct(100)) | height(pct(100))).build(), s, {.sections = names, .at = 0}, still, along, std::move(rows), Go{});
    layout::layout_tree(root, c.size, layout::default_measurer());
    const auto hit = [&](std::uint64_t id, const std::string& what, float least) {
        const Node* n = root.find(id);
        check(n != nullptr, what + " is there");
        if (n == nullptr) return;
        const Rect f = n->frame();
        check(f.size.y >= least - 0.01f, what + " is " + std::to_string(f.size.y) + " px tall");
        check(f.size.x >= 44.0f && f.origin.x >= -0.01f && f.origin.x + f.size.x <= wide + 0.01f, what + " is wide enough, and on the screen");
    };
    for (const char* id : {"slider", "hue", "switch"}) hit(node_id(id), id, touch::kTarget);
    for (std::size_t i = 0; i < 3; ++i) hit(node_id("choice", i), "a choice", 44.0f);
    for (std::size_t i = 0; i < 6; ++i) hit(node_id("swatch", i), "a swatch", touch::kTarget);
    for (std::size_t i = 0; i < 7; ++i) hit(node_id("chip", i), "a chip", touch::kTarget);
    hit(node_id("studio", part_done), "Done", touch::kTarget);
    check(slide_by(5, {.delta = {100, 0}}, 200, 0, 10) == 10.0f && slide_by(5, {.delta = {-20, 0}}, 200, 0, 10) == 4.0f, "a slider goes as far as the finger");
    check(slide_by(5, {.delta = {100, 0}, .ended = true}, 200, 0, 10) == 5.0f, "...and not when it lifts");
}
void tiles() {
    // what is touched on a tile is the tile, all over it
    const Theme t = looks::touch();
    Ctx c{{412, 740}, 3.0f, 0.0, t, nullptr};
    TermGrid g;
    g.cols = 20; g.rows = 3;
    g.lines.resize(3);
    for (auto& l : g.lines) l.cells.resize(20);
    Node root = (v(touch_tile(c, "tile", {.title = "vim", .size = {180, 150}}, touch_screen(c, "look", g, TermTheme{}, {}))) | width(pct(100)) | height(pct(100))).build();
    layout::layout_tree(root, c.size, layout::default_measurer());
    const Rect f = root.find(node_id("tile"))->frame();
    for (const Vec2 at : {Vec2{12, 12}, Vec2{90, 40}, Vec2{90, 140}}) check(Interaction::identify_control(root, f.origin + at) == node_id("tile"), "a tile takes its own touches");
    {   // the light of one that prints reaches no other: over the words of the next it would be drawn in a pass of its own
        std::vector<Node> two_;
        for (const char* id : {"one", "other"}) two_.push_back(touch_tile(c, id, {.title = "vim", .stir = 1.0f, .size = {180, 150}}, touch_screen(c, id, g, TermTheme{}, {})).build());
        Node n = touch_tiles(c, 2, std::move(two_));
        layout::layout_tree(n, c.size, layout::default_measurer());
        DrawList dl;
        render::paint(n, dl, {});
        const Rect other = n.find(node_id("other"))->frame();
        bool lit = false, apart = true;
        for (const auto& i : dl.instances()) {
            if (i.kind != static_cast<std::uint32_t>(ShapeKind::shadow) || i.rect.x >= other.left()) continue;
            lit = true;
            apart = apart && i.rect.x + i.rect.z + ink_pad(i) <= other.left();
        }
        check(lit && apart, "the light of a tile ends short of the one beside it");
    }
    {   // a line as wide as it gets ends within the tile's round corner
        for (auto& l : g.lines) for (auto& cell_ : l.cells) { cell_.text = "x"; cell_.bg = 0xff0000; cell_.default_bg = false; }
        Node n = touch_tile(c, "wide", {.title = "vim", .size = {60, 150}}, touch_screen(c, "wide look", g, TermTheme{}, {})).build();
        layout::layout_tree(n, c.size, layout::default_measurer());
        DrawList dl;
        render::paint(n, dl, {});
        const float r = t.radius_medium - 1.0f, wide = n.frame().size.x;
        int seen = 0;
        std::string said;
        bool within = true;
        for (const auto& b : dl.batches())
            for (std::uint32_t i = 0; i < b.count; ++i) {
                const auto& x = dl.instances()[b.first + i];
                if (x.color.x < 0.5f || x.color.y > 0.3f || x.color.z > 0.3f || x.rect.y > r) continue;
                ++seen;
                const float right = std::min(x.rect.x + x.rect.z, b.clip.right()), up = r + 1.0f - x.rect.y, most = wide - r - 1.0f + std::sqrt(std::max(r * r - up * up, 0.0f)) + 0.5f;
                said += "  y " + std::to_string(x.rect.y) + " to " + std::to_string(right) + " of " + std::to_string(most);
                within = within && right <= most;
            }
        check(seen > 0 && within, "what a card shows ends within its corners:" + said);
    }
    check(touch_tile(c, "a", {.title = "a"}, box().build()).build().style().moves && touch_tile_new(c, "b", "New", {100, 100}).build().style().moves, "a pressed tile is the picture it was, smaller");
    TouchKeys two{.rows = 2};
    check(two.height(true) > TouchKeys{}.height(true) && TouchKeys{.pad = TouchKeys::Pad::none}.height(false) == 0.0f, "no keys and no pad take no room");
}
}  // namespace

int main() {
    for (const float wide : {320.0f, 412.0f, 840.0f}) for (const float text : {1.0f, 1.5f}) targets(wide, text);
    for (const float wide : {320.0f, 412.0f, 840.0f}) tuning(wide);
    reading(576, 390, 3); reading(360, 600, 4); reading(320, 200, 2); low();
    inks(); presence(); pushes(); gliding(); past_the_end(); scrollbars(); sheet_pressed(); grips(); swipes(); pad(); ring(); studio(); tiles();
    std::printf("%s  %d checks, %d failures\n", failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
