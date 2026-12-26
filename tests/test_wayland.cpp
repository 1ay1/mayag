// tests/test_wayland.cpp — the Linux backend
//
// Two kinds of check live here, and the split matters because CI has no
// compositor:
//
//   * ALWAYS. The protocol tables, the evdev keymap, the damage arithmetic
//     and the graceful-degradation contract are pure logic. They run on a
//     build server with no Wayland, no GPU and no seat, and they are where the
//     bugs actually were — a wrong signature string or a shifted argument is
//     silent until it corrupts the wire.
//
//   * ONLY WITH A COMPOSITOR. Opening a real window is skipped, not failed,
//     when WAYLAND_DISPLAY is unset. A test that fails on a headless runner
//     teaches people to ignore it.

#include <mayag/mayag.hpp>
#include <mayag/platform/wayland.hpp>
#include <mayag/platform/wayland_protocol.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include <signal.h>
#include <unistd.h>

using namespace mayag;
using namespace mayag::dsl;
using namespace mayag::platform;

namespace {

int failures = 0;
int checks   = 0;

void check(bool ok, std::string_view what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("  FAIL  %.*s\n", static_cast<int>(what.size()), what.data());
    }
}

void section(std::string_view name) {
    std::printf("\n%.*s\n", static_cast<int>(name.size()), name.data());
}

// ── protocol tables ─────────────────────────────────────────────────────
//
// A wl_interface is read by libwayland on every request and event. If the
// method count disagrees with the array, or a signature has the wrong arity,
// the failure is a wire desync inside the compositor — far from the cause.
// These assertions pin the transcription against the .xml.

void test_xdg_tables() {
    section("xdg-shell tables");

    if (!wl::lib().ok) {
        std::printf("  (libwayland absent \u2014 table checks still run)\n");
    }

    const auto& x = wl::xdg();

    check(std::string_view{x.wm_base.name} == "xdg_wm_base", "wm_base is named");
    check(x.wm_base.method_count == 4, "wm_base has 4 requests");
    check(x.wm_base.event_count == 1,  "wm_base has 1 event");
    check(std::string_view{x.wm_base.methods[wl::wm_base_get_xdg_surface].name}
              == "get_xdg_surface", "get_xdg_surface is at opcode 2");
    check(std::string_view{x.wm_base.methods[wl::wm_base_pong].name} == "pong",
          "pong is at opcode 3");
    check(std::string_view{x.wm_base.events[0].name} == "ping", "ping is event 0");

    check(std::string_view{x.surface.name} == "xdg_surface", "xdg_surface is named");
    check(x.surface.method_count == 5, "xdg_surface has 5 requests");
    check(std::string_view{x.surface.methods[wl::xdg_surface_ack_configure].name}
              == "ack_configure", "ack_configure is at opcode 4");

    check(std::string_view{x.toplevel.name} == "xdg_toplevel", "xdg_toplevel is named");
    check(x.toplevel.method_count == 14, "xdg_toplevel has 14 requests");
    check(x.toplevel.event_count == 4,   "xdg_toplevel has 4 events");
    check(std::string_view{x.toplevel.methods[wl::toplevel_set_title].name}
              == "set_title", "set_title is at opcode 2");

    // The version prefixes are the subtle part: without them libwayland parses
    // a v4 event with v1 rules and desyncs the connection.
    check(std::string_view{x.toplevel.events[0].signature} == "iia",
          "toplevel.configure signature is iia");
    check(std::string_view{x.toplevel.events[2].signature} == "4ii",
          "configure_bounds carries its since-version prefix");
    check(std::string_view{x.toplevel.events[3].signature} == "5a",
          "wm_capabilities carries its since-version prefix");

    // Every message must have exactly one `types` slot per argument, or
    // libwayland walks off the end of the array.
    auto arity = [](const char* sig) {
        int n = 0;
        for (const char* p = sig; *p != '\0'; ++p) {
            if (*p == '?') continue;                 // nullable marker
            if (*p >= '0' && *p <= '9') continue;    // since-version prefix
            ++n;
        }
        return n;
    };
    check(arity(x.wm_base.methods[wl::wm_base_get_xdg_surface].signature) == 2,
          "get_xdg_surface takes 2 arguments");
    check(arity(x.surface.methods[wl::xdg_surface_set_window_geometry].signature) == 4,
          "set_window_geometry takes 4 arguments");
    check(arity(x.toplevel.methods[wl::toplevel_resize].signature) == 3,
          "resize takes 3 arguments");

    // Extension protocols.
    check(std::string_view{x.deco_manager.name} == "zxdg_decoration_manager_v1",
          "decoration manager is named");
    check(std::string_view{x.deco.methods[wl::deco_set_mode].name} == "set_mode",
          "set_mode is at opcode 1");
    check(std::string_view{x.frac.events[0].name} == "preferred_scale",
          "fractional scale event is named");
    check(std::string_view{x.cursor_dev.methods[wl::cursor_dev_set_shape].signature}
              == "uu", "cursor set_shape takes (serial, shape)");

    // Interface cross-references must be wired, or a new_id is created with a
    // null interface and the object is unusable.
    check(x.wm_base.methods[wl::wm_base_get_xdg_surface].types[0] == &x.surface,
          "get_xdg_surface constructs an xdg_surface");
    check(x.surface.methods[wl::xdg_surface_get_toplevel].types[0] == &x.toplevel,
          "get_toplevel constructs an xdg_toplevel");
    check(x.deco_manager.methods[wl::deco_manager_get_toplevel].types[1] == &x.toplevel,
          "decoration is requested for a toplevel");

    // text-input-unstable-v3, pinned against text-input-unstable-v3.xml.
    check(std::string_view{x.text_input_mgr.name} == "zwp_text_input_manager_v3" &&
          x.text_input_mgr.method_count == 2, "text input manager: 2 requests");
    check(x.text_input_mgr.methods[wl::text_input_mgr_get_text_input].types[0] == &x.text_input,
          "get_text_input constructs a zwp_text_input_v3");
    check(x.text_input.method_count == 8 && x.text_input.event_count == 6,
          "text input: 8 requests, 6 events");
    check(std::string_view{x.text_input.methods[wl::text_input_commit].name} == "commit",
          "commit is at opcode 7");
    check(std::string_view{x.text_input.methods[wl::text_input_set_cursor_rectangle].name} ==
              "set_cursor_rectangle" &&
          arity(x.text_input.methods[wl::text_input_set_cursor_rectangle].signature) == 4,
          "set_cursor_rectangle is opcode 6, (x, y, w, h)");
    check(std::string_view{x.text_input.events[2].name} == "preedit_string" &&
          std::string_view{x.text_input.events[2].signature} == "?sii",
          "preedit_string carries (text?, begin, end)");
    check(std::string_view{x.text_input.events[5].name} == "done", "done is event 5");
}

// ── client-side key repeat ─────────────────────────────────────────────────────

void test_key_repeat() {
    section("key repeat");
    wldetail::KeyRepeat r;
    r.rate = 25; r.delay = 600;
    r.press(14, true, 10.0);                              // backspace held at t=10
    check(r.due(10.5) == 0, "nothing before the delay");
    check(r.due(10.6) == 1, "first repeat at the delay");
    check(r.due(10.62) == 0 && r.due(10.64) == 1, "then one every 1/rate s");
    check(r.due(20.0) <= 4, "a stalled loop gets a bounded burst, not hundreds");
    r.release(30);
    check(r.active(), "releasing another key keeps the repeat");
    r.release(14);
    check(!r.active() && r.due(30.0) == 0, "releasing the key stops it");
    r.press(42, false, 0.0);
    check(!r.active(), "a non-repeating key (shift) never repeats");
    r.rate = 0;
    r.press(14, true, 0.0);
    check(!r.active(), "rate 0 disables repeat, per wl_keyboard.repeat_info");
    check(wldetail::is_modifier_evdev(42) && wldetail::is_modifier_evdev(29) &&
          !wldetail::is_modifier_evdev(30), "modifier evdev codes");
    // Named keys come from the keysym: caps:escape, virtual keyboards.
    check(wldetail::key_from_keysym(0xff1b) == Key::escape && wldetail::key_from_keysym(0xff08) == Key::backspace &&
          wldetail::key_from_keysym(0xfe20) == Key::tab && wldetail::key_from_keysym(0xffc9) == Key::f12,
          "keysym -> named key");
    check(wldetail::key_from_keysym('a') == Key::unknown, "key_from_keysym names only named keys");
    // resolve_key: position for real keyboards, the keymap for virtual ones
    check(wldetail::resolve_key(16, 'a') == Key::a, "AZERTY's A key is A (ctrl+a is the key labelled A, as in GTK/Qt)");
    check(wldetail::resolve_key(2, 'e') == Key::e, "a virtual keymap's `e` on code 2 is E, not the digit 1");
    check(wldetail::resolve_key(46, 0x6d3) == Key::c, "a Cyrillic letter keeps its position: ctrl+c still copies");
    check(wldetail::resolve_key(30, 0) == Key::a, "no keymap: by position");
    check(wldetail::resolve_key(58, 0xff1b) == Key::escape, "caps:escape is Escape");
    check(wldetail::resolve_key(1, 'a') == Key::a, "a virtual keymap's `a` on code 1 is A, not Esc");
    check(wldetail::resolve_key(28, 'Z') == Key::z, "...and its `Z` on code 28 is Z, not Enter");
    check(wldetail::resolve_key(1, 0x6c1) == Key::unknown, "a letter on Escape's code types the letter: it is not Escape");
    check(wldetail::resolve_key(14, '"') == Key::unknown, "...nor is a virtual keymap's `\"` on code 14 Backspace");
    check(wldetail::resolve_key(14, 0xff08) == Key::backspace && wldetail::resolve_key(40, '"') == Key::quote,
          "the real Backspace and the real quote key are themselves");
    // the rest of a full keyboard, for a terminal that reports every key
    check(wldetail::key_from_keysym(0xffca) == Key::f13 && wldetail::key_from_keysym(0xffd5) == Key::f24, "F13..F24");
    check(wldetail::resolve_key(71, 0xffb7) == Key::n7 && wldetail::location_of(71, 0xffb7) == KeyLocation::keypad,
          "the keypad's 7 is Key::n7 on the keypad");
    check(wldetail::resolve_key(71, 0xff95) == Key::home && wldetail::location_of(71, 0xff95) == KeyLocation::keypad,
          "...and with num lock off, the keypad's Home");
    check(wldetail::key_from_keysym(0xffab) == Key::kp_add && wldetail::key_from_keysym(0xffaa) == Key::kp_multiply,
          "the keypad's + and * have keys of their own");
    check(wldetail::location_of(54, 0xffe2) == KeyLocation::right && wldetail::location_of(42, 0xffe1) == KeyLocation::left &&
              wldetail::location_of(30, 'a') == KeyLocation::standard,
          "left and right modifiers");
    check(wldetail::us_char(46) == U'c' && wldetail::us_char(2) == U'1' && wldetail::us_char(13) == U'=' && wldetail::us_char(28) == 0,
          "the base layout key: the US character at the key's position");
    check(wldetail::key_from_keysym(0x1008ff14) == Key::media_play_pause && wldetail::key_from_keysym(0x1008ff12) == Key::volume_mute,
          "media keys");
}

// ── input methods: text-input-v3 state machine ──────────────────────────────
//
// What fcitx5/ibus send while typing こんにちは, and what mayag emits.

void test_text_input_state() {
    section("text-input-v3");
    wldetail::TextInputState ti;
    std::vector<Event> out;
    const auto sink = [&](Event e) { out.push_back(std::move(e)); };

    ti.on_preedit("こ", 3, 3);
    ti.on_done(sink);
    check(out.size() == 1 && std::holds_alternative<ComposeEvent>(out[0]) &&
          std::get<ComposeEvent>(out[0]).text == "こ" && std::get<ComposeEvent>(out[0]).caret == 3,
          "preedit -> ComposeEvent with the caret");
    out.clear();

    ti.on_preedit("こんにちは", 0, 15);
    ti.on_done(sink);
    check(out.size() == 1 && std::get<ComposeEvent>(out[0]).selection_end == 15,
          "a converted clause is a highlighted range");
    out.clear();

    // Commit: preedit cleared and commit string in ONE done.
    ti.on_commit("今日は");
    ti.on_preedit(nullptr, 0, 0);
    ti.on_done(sink);
    check(out.size() == 2 && std::holds_alternative<ComposeEndEvent>(out[0]) &&
          std::holds_alternative<TextEvent>(out[1]) && std::get<TextEvent>(out[1]).text == "今日は",
          "commit: composition ends, then the text");
    out.clear();

    // Nothing pending: done is a no-op.
    ti.on_done(sink);
    check(out.empty(), "an empty done emits nothing");

    // A bare commit with no composition (e.g. an emoji picker).
    ti.on_commit("😀");
    ti.on_done(sink);
    check(out.size() == 1 && std::get<TextEvent>(out[0]).text == "😀", "a bare commit types");
    out.clear();

    // Focus leaves mid-composition: it is abandoned.
    ti.on_preedit("ni", -1, -1);
    ti.on_done(sink);
    check(std::get<ComposeEvent>(out.back()).caret == 2, "cursor -1 means the end");
    out.clear();
    ti.reset(sink);
    check(out.size() == 1 && std::holds_alternative<ComposeEndEvent>(out[0]), "leaving abandons the preedit");
}

// ── keymap ──────────────────────────────────────────────────────────────

void test_evdev_keymap() {
    section("evdev keycodes");

    using wldetail::key_from_evdev;

    // Letters are POSITIONAL. Code 30 is the key left of the home row on every
    // layout; it is 'a' on QWERTY and that is what mayag means by Key::a.
    check(key_from_evdev(30) == Key::a, "code 30 is A");
    check(key_from_evdev(44) == Key::z, "code 44 is Z");
    check(key_from_evdev(16) == Key::q, "code 16 is Q");
    check(key_from_evdev(2)  == Key::n1, "code 2 is 1");
    check(key_from_evdev(11) == Key::n0, "code 11 is 0");

    check(key_from_evdev(1)   == Key::escape,    "code 1 is escape");
    check(key_from_evdev(28)  == Key::enter,     "code 28 is enter");
    check(key_from_evdev(14)  == Key::backspace, "code 14 is backspace");
    check(key_from_evdev(15)  == Key::tab,       "code 15 is tab");
    check(key_from_evdev(57)  == Key::space,     "code 57 is space");
    check(key_from_evdev(111) == Key::del,       "code 111 is delete");

    check(key_from_evdev(103) == Key::up,    "code 103 is up");
    check(key_from_evdev(108) == Key::down,  "code 108 is down");
    check(key_from_evdev(105) == Key::left,  "code 105 is left");
    check(key_from_evdev(106) == Key::right, "code 106 is right");

    // Both physical modifiers of a pair must map to the same logical key, or
    // right-shift silently stops working.
    check(key_from_evdev(42) == Key::shift && key_from_evdev(54) == Key::shift,
          "both shifts map to Key::shift");
    check(key_from_evdev(29) == Key::ctrl && key_from_evdev(97) == Key::ctrl,
          "both ctrls map to Key::ctrl");
    check(key_from_evdev(125) == Key::super && key_from_evdev(126) == Key::super,
          "both supers map to Key::super");

    check(key_from_evdev(59) == Key::f1 && key_from_evdev(88) == Key::f12,
          "function keys span f1..f12");

    // Unknown codes must be inert rather than aliasing a real key.
    check(key_from_evdev(0)     == Key::unknown, "code 0 is unknown");
    check(key_from_evdev(9999)  == Key::unknown, "out-of-range code is unknown");
}

// ── damage arithmetic ───────────────────────────────────────────────────

void test_damage_union() {
    section("damage union");

    using wldetail::union_rect;

    const Rect a{10, 10, 20, 20};
    const Rect b{50, 60, 10, 10};

    // Empty is the identity, so a fresh buffer accumulates correctly.
    check(union_rect(Rect{}, a) == a, "empty union x is x");
    check(union_rect(a, Rect{}) == a, "x union empty is x");

    const Rect u = union_rect(a, b);
    check(u.left() == 10 && u.top() == 10, "union keeps the min corner");
    check(u.right() == 60 && u.bottom() == 70, "union keeps the max corner");

    // Containment must not grow the rect.
    const Rect outer{0, 0, 100, 100};
    check(union_rect(outer, a) == outer, "union with a contained rect is stable");

    // Union is commutative; a damage set must not depend on visit order.
    check(union_rect(a, b) == union_rect(b, a), "union is commutative");
}

// ── graceful degradation ────────────────────────────────────────────────
//
// The contract that makes shipping this safe: a binary built WITH Wayland,
// run WITHOUT one, must return nullopt rather than crashing or aborting, so
// the runtime can fall back to headless.

void test_no_compositor_is_not_a_crash() {
    section("degradation");

    // Point the client at a socket that cannot exist.
    const char* saved = ::getenv("WAYLAND_DISPLAY");
    const std::string keep = saved != nullptr ? saved : "";

    ::setenv("WAYLAND_DISPLAY", "mayag-nonexistent-socket", 1);
    ::unsetenv("WAYLAND_SOCKET");

    WindowConfig cfg;
    cfg.title = "should not open";
    auto w = WaylandWindow::open(cfg);
    check(!w.has_value(), "a missing compositor yields nullopt, not a crash");

    if (!keep.empty()) ::setenv("WAYLAND_DISPLAY", keep.c_str(), 1);
    else               ::unsetenv("WAYLAND_DISPLAY");
}

// ── the real thing ──────────────────────────────────────────────────────

void test_live_window() {
    section("live compositor");

    const char* disp = ::getenv("WAYLAND_DISPLAY");
    if (disp == nullptr || *disp == '\0' || !wl::lib().ok) {
        std::printf("  (no compositor \u2014 skipped)\n");
        return;
    }

    WindowConfig cfg;
    cfg.title = "mayag test";
    cfg.size  = {640, 400};

    auto win = WaylandWindow::open(cfg);
    check(win.has_value(), "a window opens on a live compositor");
    if (!win) return;

    check(win->is_open(), "the window reports open");
    check(win->size().x > 0 && win->size().y > 0, "the window has a size");
    check(win->dpi_scale() > 0.0f, "the scale is positive");
    check(win->now() >= 0.0, "the clock runs");

    // A frame must actually reach the compositor.
    auto ui = v(text<"mayag on wayland"> | font(18) | fg(colors::white))
              | pad(24) | bg(rgb<0x0B0D10>);
    Node tree = ui.build();
    layout::layout_tree(tree, win->size(), layout::default_measurer());

    DrawList dl;
    render::paint(tree, dl, {});
    check(!dl.instances().empty(), "the frame has something in it");

    for (int i = 0; i < 3; ++i) {
        win->present(dl, rgb<0x0B0D10>);
        (void)win->dispatch();
    }
    check(win->frames_presented() >= 1, "frames were presented");

    // Triple buffering: three presents must not all be dropped.
    check(win->frames_dropped() < 3, "buffers rotate rather than starving");

    // Read-back proves pixels were rendered, not just committed.
    const auto px = win->read_pixels();
    check(px.size() == static_cast<std::size_t>(win->size().x * win->dpi_scale()) *
                       static_cast<std::size_t>(win->size().y * win->dpi_scale()) * 4,
          "read_pixels returns a full RGBA frame");

    bool any_lit = false;
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
        if (px[i] > 8 || px[i + 1] > 8 || px[i + 2] > 8) { any_lit = true; break; }
    }
    check(any_lit, "the frame is not blank");

    // Moving the window must not invalidate the listener pointers libwayland
    // holds — this is what the heap-pinned Impl exists to guarantee, and it
    // segfaulted before that fix.
    WaylandWindow moved = std::move(*win);
    check(moved.is_open(), "a moved window is still open");
    moved.present(dl, rgb<0x0B0D10>);
    const auto after = moved.dispatch();
    (void)after;
    check(moved.frames_presented() >= 1, "a moved window still presents");
}

// A client that pastes our text owns the pipe we write it to: it may stop
// reading, or leave. Neither holds the writer for ever, and neither ends
// the process (a write to a pipe with no reader raises SIGPIPE).
void test_clipboard_pipe() {
    std::printf("\n-- clipboard: the pipe is the other client's --\n");
    const std::string big(4u << 20, 'x');   // more than any pipe holds
    {
        int fds[2];
        check(::pipe(fds) == 0, "a pipe");
        ::close(fds[0]);
        WaylandWindow::write_clipboard_fd(fds[1], big);
        sigset_t pending;
        sigemptyset(&pending);
        (void)::sigpending(&pending);
        check(sigismember(&pending, SIGPIPE) == 0, "a reader that left: the write returns, the process lives, no SIGPIPE is left behind");
    }
    {
        int fds[2];
        check(::pipe(fds) == 0, "a pipe");
        const auto t0 = std::chrono::steady_clock::now();
        WaylandWindow::write_clipboard_fd(fds[1], big);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        check(ms >= 1500 && ms < 5000, "a reader that reads nothing: given up on after its 2 s, not waited on for ever");
        ::close(fds[0]);
    }
}

}  // namespace

int main() {
    std::printf("mayag wayland backend\n");
    std::printf("=====================\n");

    test_xdg_tables();
    test_key_repeat();
    test_text_input_state();
    test_evdev_keymap();
    test_damage_union();
    test_clipboard_pipe();
    test_no_compositor_is_not_a_crash();
    test_live_window();

    std::printf("\n%s  %d checks, %d failures\n",
                failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
