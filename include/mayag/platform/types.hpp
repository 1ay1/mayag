#pragma once
// mayag::platform types shared by every backend and by the runtime.
// Split out so a backend header can include these without pulling in the
// backend-selection logic that in turn includes the backend.

#include "../core/color.hpp"
#include "../core/cursor.hpp"   // CursorShape: core vocabulary, re-exported here
#include "../core/geometry.hpp"
#include "../core/sync.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace mayag::platform {

/// Wayland: the main window asked for a title bar and the desktop draws none
/// (GNOME). The window can then be resized by its edges, which the backend sees
/// to; a program that wants buttons and something to drag draws them itself.
[[nodiscard]] inline Flag& bare_window() noexcept {
    static Flag bare;
    return bare;
}

/// Whether the main window's frames are drawn by the CPU, because there is no
/// GPU to be had or it was asked for: worth fewer and simpler ones. Kept by the
/// Wayland backend; the others always have one.
[[nodiscard]] inline Flag& on_cpu() noexcept {
    static Flag cpu;
    return cpu;
}

/// Another client asked for our clipboard (Wayland: wl_data_source.send):
/// the text to write into `fd`, then close it. The window only records it;
/// the host does the write off the UI thread (a reader that stalls must not
/// stall a frame).
struct ClipboardSend {
    int         fd = -1;
    std::string text;
};

/// One kind of data on the clipboard: its MIME type ("image/png",
/// "text/plain", "text/uri-list") and its bytes.
struct ClipItem {
    std::string mime;
    std::string data;
};

/// When the display last refreshed and how often it does, as reported by the
/// compositor (wp_presentation). The host schedules frames against this.
struct DisplayTiming {
    std::chrono::steady_clock::time_point vblank{};   ///< a recent refresh
    std::chrono::nanoseconds              period{};   ///< refresh interval
    std::uint64_t                         seq = 0;    ///< bumps on each new report
};

/// Input to photon, measured: from when mayag received an input event to
/// when the frame showing it was put on the display.
struct PhotonStats {
    double last_ms  = 0.0;
    double mean_ms  = 0.0;
    double worst_ms = 0.0;   ///< over the recent window
    double p50_ms   = 0.0;   ///< median of the recent window
    double p95_ms   = 0.0;
    double best_ms  = 0.0;
    /// Mean of each stage: the event reaching this process, this process
    /// drawing and committing it, the compositor putting it on the display.
    std::array<double, 3> stage_ms{};
    int    samples  = 0;
};

struct WindowConfig {
    std::string title = "mayag";
    /// Wayland: which application this is, the name of its .desktop file. The
    /// desktop takes the icon and name from there, and window rules match it.
    std::string app_id = "mayag";
    Vec2        size{1024, 640};
    /// Optional outer-frame origin in physical screen pixels; ignored when unsupported.
    std::optional<Vec2> screen_position;
    /// the smallest the user can resize it to, logical px (0: the platform's floor)
    Vec2        min_size{};
    bool        resizable   = true;
    bool        decorated   = true;
    bool        transparent = false;
    bool        vsync       = true;
    /// Wayland: a first frame that is ready before the GPU goes out on the CPU
    /// (the same picture), instead of waiting for the driver to start.
    bool        cpu_first   = false;
    /// Wayland: the window opens at once, plain `background` all over, and the
    /// first frame is drawn into it. A compositor settles a window's size (and
    /// scale) only when something is in it, which takes it a refresh or two:
    /// they pass while the program starts. Not for a transparent window.
    bool        map_early   = false;
    Color<Srgb> background  = rgb<0x0B0D10>;
    /// A secondary window of an app that already has one: no app-level setup
    /// (activation, launch handshake), placed near the main window.
    bool        child       = false;
    /// macOS: ⌥ is Alt/Meta for the app (⌥b = Alt+b) instead of typing
    /// characters (⌥e ´ then e = é, ⌥2 = ™). Off is the Mac convention;
    /// terminals offer it for readline/emacs. ⌥ with keys that type nothing
    /// (arrows, Delete) is Alt either way.
    bool        option_as_alt = false;
    /// Wayland (wlr-layer-shell): not a window but a panel beside the pointer,
    /// as an icon in a bar opens. It lies over everything, has the keyboard,
    /// and a press anywhere else is a CloseRequest. `size` is the most it
    /// gets. Opening fails where the desktop has no such thing: ask
    /// platform::has_popovers() first.
    bool        popover     = false;
    /// A child's parent, as the parent's window gave it (foreign_handle()):
    /// the child is its dialog -- above it, and floating in a tiling WM.
    /// Empty, or a platform without one: a window of its own.
    std::string parent{};
};

/// Where a popover of `size` goes on an output of `full`, of which bars leave
/// `usable`: beside the bar the pointer is on, centred on the pointer, and
/// inside the output. With the pointer elsewhere (a key opened it), or unknown,
/// the top right corner.
[[nodiscard]] constexpr Rect place_popover(Vec2 full, Vec2 usable, std::optional<Vec2> pointer, Vec2 size) noexcept {
    const auto least = [](float a, float b) { return a < b ? a : b; };
    const auto most  = [](float a, float b) { return a > b ? a : b; };
    const Vec2 bars{most(0.0f, full.x - usable.x), most(0.0f, full.y - usable.y)};
    const Vec2 p = pointer.value_or(Vec2{full.x * 0.5f, full.y * 0.5f});
    const float top = p.y, bottom = full.y - p.y, left = p.x, right = full.x - p.x;
    // Whether the bar runs along the top or the bottom: by where room is kept
    // for one, since in a corner two edges are near.
    const bool upright = (bars.y > 0.0f) != (bars.x > 0.0f) ? bars.y > 0.0f : least(top, bottom) <= least(left, right);
    const float near = upright ? least(top, bottom) : least(left, right);
    // A bar that reserves no room (it hides, or floats) is taken to be as
    // deep on the far side of the pointer as on the near one.
    const float reserved = upright ? bars.y : bars.x;
    const float bar = reserved > 0.0f ? reserved : least(most(24.0f, near * 2.0f), 64.0f);
    const bool on_bar = pointer.has_value() && near <= bar;
    size.x = least(size.x, full.x - (on_bar && !upright ? bar : 0.0f));
    size.y = least(size.y, full.y - (on_bar && !upright ? 0.0f : on_bar ? bar : bars.y));
    const auto within = [&](float v, float room) { return most(0.0f, least(v, room)); };
    if (!on_bar) return Rect{full.x - size.x, within(bars.y, full.y - size.y), size.x, size.y};
    if (upright) return Rect{within(p.x - size.x * 0.5f, full.x - size.x), near == top ? bar : full.y - bar - size.y, size.x, size.y};
    return Rect{near == left ? bar : full.x - bar - size.x, within(p.y - size.y * 0.5f, full.y - size.y), size.x, size.y};
}

/// How a window meets the desktop behind it, beyond its pixels' alpha:
///   blur    what shows through its translucent pixels is blurred by this
///           radius, px (the compositor's own blur: macOS, Windows' acrylic);
///           0 = sharp
///   radius  its corners cut round to this, logical px -- an undecorated
///           window only (a decorated one wears the system's); 0 = square
struct WindowBackdrop {
    float blur   = 0.0f;
    float radius = 0.0f;
    friend constexpr bool operator==(const WindowBackdrop&, const WindowBackdrop&) = default;
};

}  // namespace mayag::platform
