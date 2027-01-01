#pragma once
#include "target.hpp"
// mayag::app — input events
//
// The closed sum type of everything that can come from the outside world.
// A GPU UI takes richer input than a terminal one: sub-pixel cursor
// positions, pressure, pinch-zoom, high-resolution scroll deltas, IME
// composition. All of it lands here as plain data.
//
// Deliberately platform-neutral: the Win32 / Cocoa / X11 / Wayland / browser
// layers translate INTO this, and nothing above this file knows they exist.

#include "geometry.hpp"

#include <cstdint>
#include <string>
#include <optional>
#include <variant>
#include <vector>

namespace mayag {

// ── keyboard ────────────────────────────────────────────────────────────

/// Physical keys we name. Printable characters arrive as `TextEvent` instead,
/// because "which key produced this character" is a layout question the
/// platform already answered.
enum class Key : std::uint16_t {
    unknown = 0,
    // editing
    enter, tab, backspace, del, insert, escape, space,
    // navigation
    left, right, up, down, home, end, page_up, page_down,
    // modifiers (as keys, for chord detection)
    shift, ctrl, alt, super, caps_lock,
    // function
    f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12,
    // letters — named so shortcuts are readable: `key == Key::s`
    a, b, c, d, e, f, g, h, i, j, k, l, m,
    n, o, p, q, r, s, t, u, v, w, x, y, z,
    // digits
    n0, n1, n2, n3, n4, n5, n6, n7, n8, n9,
    // punctuation commonly bound
    minus, equal, bracket_left, bracket_right, backslash,
    semicolon, quote, comma, period, slash, grave,
    // the rest of a full keyboard (a terminal reports every key: kitty's
    // keyboard protocol). The keypad's digits, / - . = , are the main
    // block's keys with KeyLocation::keypad; these have no twin there.
    f13, f14, f15, f16, f17, f18, f19, f20, f21, f22, f23, f24,
    print_screen, scroll_lock, num_lock, pause, menu,
    kp_multiply, kp_add, kp_begin,
    media_play_pause, media_stop, media_next, media_prev,
    volume_down, volume_up, volume_mute,
    hyper, meta, level3_shift, level5_shift,
};

/// Where a key sits, for the keys a keyboard has twice: the right Shift is
/// Key::shift at `right`, the keypad's 7 is Key::n7 at `keypad` (and its
/// arrows, Enter, Home... the main block's keys at `keypad`), as the DOM's
/// KeyboardEvent.location has it.
enum class KeyLocation : std::uint8_t { standard, left, right, keypad };

/// Which keyboard conventions a key press follows. The Mac's: Cmd is the
/// accelerator, Option moves by word, Cmd by line. Everyone else's (the PC):
/// Ctrl is the accelerator and moves by word, Home/End by line. This is
/// DATA carried by every key event, not a compile-time branch: one
/// implementation serves both, and a test on any machine can press keys the
/// other way (mayag's single platform decision is native_keymap()).
enum class Keymap : std::uint8_t { pc, mac };

/// The convention of the machine this build runs on. The ONLY platform
/// conditional about keys in mayag.
[[nodiscard]] constexpr Keymap native_keymap() noexcept {
#if MAYAG_OS_APPLE
    return Keymap::mac;
#else
    return Keymap::pc;
#endif
}

/// Modifier state as a bitmask. `super` is Cmd on macOS, Win on Windows.
struct Mods {
    bool shift = false;
    bool ctrl  = false;
    bool alt   = false;
    bool super = false;
    /// The conventions the keyboard follows (not part of which keys are
    /// held: == compares the four modifiers only).
    Keymap keymap = native_keymap();

    friend constexpr bool operator==(Mods a, Mods b) noexcept {
        return a.shift == b.shift && a.ctrl == b.ctrl && a.alt == b.alt && a.super == b.super;
    }

    [[nodiscard]] constexpr bool mac() const noexcept { return keymap == Keymap::mac; }
    /// The "primary" accelerator held: Cmd on the Mac, Ctrl elsewhere.
    /// Writing `m.primary()` instead of `m.ctrl` is the difference between an
    /// app that feels native on macOS and one that does not.
    [[nodiscard]] constexpr bool primary() const noexcept { return mac() ? super : ctrl; }
    /// The primary accelerator (plus shift if asked) in a keymap: what a test
    /// or script sends for "cmd-s" so it means the same on every platform.
    [[nodiscard]] static constexpr Mods cmd(bool with_shift = false, Keymap k = native_keymap()) noexcept {
        return k == Keymap::mac ? Mods{.shift = with_shift, .super = true, .keymap = k}
                                : Mods{.shift = with_shift, .ctrl = true, .keymap = k};
    }
    [[nodiscard]] constexpr bool none() const noexcept {
        return !shift && !ctrl && !alt && !super;
    }
    /// The lock STATES (on/off) as the key happened: what a terminal reports
    /// with the key (kitty's keyboard protocol). Not modifiers a shortcut
    /// matches: == and none() ignore them, so Caps Lock never breaks ctrl+s.
    bool caps_lock = false;
    bool num_lock  = false;
};

struct KeyEvent {
    Key  key = Key::unknown;
    Mods mods{};
    bool repeat = false;   ///< generated by key-repeat, not a fresh press
    /// Left/right/keypad, for the keys a keyboard has twice.
    KeyLocation location = KeyLocation::standard;
    /// The key's characters, as the platform's layout knows them (0 when
    /// it doesn't, or the key has none): `unshifted` -- the a of shift+a,
    /// the 1 of shift+1 on US; `shifted` -- the key with shift on its
    /// layout (A, !); `base` -- the key's character on a US layout, by
    /// position (the c of ctrl+с on a Russian one). A terminal reports
    /// them so a program can match ctrl+plus however the user's keyboard
    /// makes it.
    char32_t unshifted = 0;
    char32_t shifted = 0;
    char32_t base = 0;
    /// The character this press types (the TextEvent that follows it has it
    /// too), when it types exactly one; 0 for none (ctrl+c, a dead key).
    char32_t text = 0;
    friend constexpr bool operator==(const KeyEvent&, const KeyEvent&) = default;
};

/// A key let go. Only programs that care (a terminal reporting releases to
/// a game or an editor, kitty's keyboard protocol) handle it; to the rest
/// key input is presses, as before. The fields are the press's.
struct KeyUpEvent {
    Key  key = Key::unknown;
    Mods mods{};
    KeyLocation location = KeyLocation::standard;
    char32_t unshifted = 0;
    char32_t shifted = 0;
    char32_t base = 0;
    friend constexpr bool operator==(const KeyUpEvent&, const KeyUpEvent&) = default;
};

/// Committed text. Separate from KeyEvent because one keypress can produce
/// zero characters (dead keys), one, or many (IME commit, paste).
struct TextEvent {
    std::string text;
    /// Typed by the KeyEvent just before it (that event's `text`), not an
    /// input method's commit: a program that reports every key with its
    /// text has already sent this one.
    bool from_key = false;
    /// The modifiers of the key that typed it (from_key): alt+b types "b",
    /// which a terminal has already sent as ESC b.
    Mods mods{};
    friend bool operator==(const TextEvent&, const TextEvent&) = default;
};

/// Text being COMPOSED but not yet committed.
///
/// Typing Japanese, Chinese or Korean goes through an input method: the user
/// types `konnichiwa`, the IME shows a growing preedit (k → ko → こん →
/// こんにちは), offers candidates, and only on confirmation does committed
/// text appear. Without this the framework cannot be used in those languages
/// at all — the keystrokes arrive as Latin letters and the composition never
/// happens.
///
/// Preedit is NOT model state. It belongs to the input method until it
/// commits, which is why it arrives as an event carrying the whole current
/// string rather than as incremental edits.
struct ComposeEvent {
    /// The full in-progress string, replacing any previous preedit.
    std::string text;

    /// Byte range within `text` the IME wants highlighted (the clause being
    /// converted). Equal values mean no selection.
    std::uint32_t selection_start = 0;
    std::uint32_t selection_end   = 0;

    /// Where the caret sits within the preedit, in bytes.
    std::uint32_t caret = 0;

    friend bool operator==(const ComposeEvent&, const ComposeEvent&) = default;
};

/// The input method abandoned or finished composition without committing.
struct ComposeEndEvent {
    friend constexpr bool operator==(ComposeEndEvent, ComposeEndEvent) = default;
};

// ── pointer ─────────────────────────────────────────────────────────────

enum class MouseButton : std::uint8_t { left, right, middle, back, forward };

struct MouseMove {
    Vec2 position{};    ///< in logical pixels, origin top-left
    Vec2 delta{};       ///< movement since the last event
    Mods mods{};
    friend constexpr bool operator==(const MouseMove&, const MouseMove&) = default;
};

struct MouseDown {
    Vec2        position{};
    MouseButton button = MouseButton::left;
    Mods        mods{};
    int         click_count = 1;   ///< 2 = double-click, 3 = triple
    /// When the press happened, in seconds on the platform's input clock
    /// (any epoch; only differences are used). < 0: unknown, the runtime
    /// uses the time it handles the event -- which a busy frame delays, so
    /// a backend that has the real timestamp should always pass it.
    double      time = -1.0;
    /// The control under the press (its node id; 0 = none), filled in by the
    /// runtime before the program sees the event -- so on(MouseDown) can tell
    /// "a click on a chip" from "a click on the canvas under it" from the
    /// tree it already drew, never from rects the view stashed in the model.
    std::uint64_t control = 0;
    friend constexpr bool operator==(const MouseDown&, const MouseDown&) = default;
};

struct MouseUp {
    Vec2        position{};
    MouseButton button = MouseButton::left;
    Mods        mods{};
    bool        cancelled = false;   ///< nobody let go: the system took the finger for itself (a call, the way home). Nothing was chosen
    friend constexpr bool operator==(const MouseUp&, const MouseUp&) = default;
};

/// Scroll in logical pixels, not "lines" or "clicks". Trackpads produce
/// smooth sub-pixel deltas; wheels produce quantised jumps. Both normalise
/// here so a scroll view does not need to know which it got.
struct ScrollEvent {
    Vec2 delta{};
    Vec2 position{};
    Mods mods{};
    bool momentum = false;   ///< kinetic phase after the finger lifted
    /// Pixel-exact deltas (a trackpad, a Magic Mouse, a precision touchpad):
    /// they already move as the finger does -- content should follow them
    /// 1:1 at once, not ease toward them (that lags the finger). False for a
    /// notched wheel, whose coarse jumps want a glide.
    bool precise = false;
    /// The finger that dragged lifted (no delta), at `velocity` px/s: what
    /// settles where it is let go -- a sheet, a swiped row -- decides by it.
    bool ended = false;
    Vec2 velocity{};
    /// A finger on the screen: until it ended, and in the glide after, it is of
    /// what it began on, wherever that has moved to.
    bool touch = false;
    /// Where that finger is now, whatever axis its drag keeps to (`position` is where it began).
    Vec2 at{};
    friend constexpr bool operator==(const ScrollEvent&, const ScrollEvent&) = default;
};

// ── window ──────────────────────────────────────────────────────────────

/// What the system draws over the window's edges, logical px: a phone's status
/// bar, its camera, the strip a swipe home starts on, and its keyboard. The
/// window reaches under all of it, so a background goes edge to edge; what is
/// read or touched keeps clear. All zero on a desktop.
struct SafeArea {
    Insets edges{};          ///< bars and cutouts
    float  keyboard = 0.0f;  ///< the keyboard's height from the bottom edge; 0: hidden
    /// What to keep clear of below: whichever reaches higher.
    [[nodiscard]] constexpr float bottom() const noexcept { return keyboard > edges.bottom ? keyboard : edges.bottom; }
    /// The edges, with the keyboard: a page's padding.
    [[nodiscard]] constexpr Insets all() const noexcept { return Insets{edges.top, edges.right, bottom(), edges.left}; }
    friend constexpr bool operator==(const SafeArea&, const SafeArea&) = default;
};

/// The window's size, its scale, or its safe area changed (a keyboard sliding
/// in is one of these a frame).
struct ResizeEvent {
    Vec2  size{};            ///< logical client size
    float dpi_scale = 1.0f;  ///< physical / logical
    std::optional<Vec2> screen_position{}; ///< normal outer-frame origin in physical screen pixels, when known
    SafeArea safe{};
    friend constexpr bool operator==(const ResizeEvent&, const ResizeEvent&) = default;
};

struct FocusEvent {
    bool focused = true;
    friend constexpr bool operator==(FocusEvent, FocusEvent) = default;
};

/// Whether anyone can see the window: not on another workspace, minimised,
/// covered, or on a screen that is off. While nobody can, nothing is drawn and
/// no frame clock ticks; a program may also do less of whatever it draws from.
/// Wayland tells it by the frames nobody asks for, so a second late.
struct SightEvent {
    bool seen = true;
    friend constexpr bool operator==(SightEvent, SightEvent) = default;
};

struct CloseRequest {
    friend constexpr bool operator==(CloseRequest, CloseRequest) = default;
};

/// Files dragged in from the OS (Finder, Explorer, a Linux file manager)
/// and dropped at `position`: their absolute local paths.
struct DropEvent {
    std::vector<std::string> paths;
    Vec2 position{};
    friend bool operator==(const DropEvent&, const DropEvent&) = default;
};

/// Emitted once per display refresh when an animation is running.
struct FrameEvent {
    double time    = 0.0;   ///< seconds since app start
    double delta   = 0.0;   ///< seconds since the previous frame
    friend constexpr bool operator==(FrameEvent, FrameEvent) = default;
};

// ── the sum ─────────────────────────────────────────────────────────────

using Event = std::variant<
    KeyEvent, TextEvent, ComposeEvent, ComposeEndEvent,
    MouseMove, MouseDown, MouseUp, ScrollEvent,
    ResizeEvent, FocusEvent, SightEvent, CloseRequest, FrameEvent, DropEvent, KeyUpEvent>;

// ── helpers ─────────────────────────────────────────────────────────────

/// `key(ev, Key::s, {.super = true})` — reads like the shortcut it matches.
[[nodiscard]] inline bool key_pressed(const Event& ev, Key k, Mods mods = {}) noexcept {
    const auto* ke = std::get_if<KeyEvent>(&ev);
    return ke != nullptr && ke->key == k && ke->mods == mods;
}

/// Accelerator match using the platform's primary modifier.
[[nodiscard]] inline bool shortcut(const Event& ev, Key k, bool shift = false) noexcept {
    const auto* ke = std::get_if<KeyEvent>(&ev);
    if (ke == nullptr || ke->key != k) return false;
    return ke->mods.primary() && ke->mods.shift == shift && !ke->mods.alt;
}

/// Pointer position for any event that carries one.
[[nodiscard]] inline std::optional<Vec2> event_position(const Event& ev) noexcept {
    if (const auto* p = std::get_if<MouseMove>(&ev))   return p->position;
    if (const auto* p = std::get_if<MouseDown>(&ev))   return p->position;
    if (const auto* p = std::get_if<MouseUp>(&ev))     return p->position;
    if (const auto* p = std::get_if<ScrollEvent>(&ev)) return p->position;
    return std::nullopt;
}

}  // namespace mayag
