#pragma once
// mayag::platform types shared by every backend and by the runtime.
// Split out so a backend header can include these without pulling in the
// backend-selection logic that in turn includes the backend.

#include "../core/color.hpp"
#include "../core/cursor.hpp"   // CursorShape: core vocabulary, re-exported here
#include "../core/geometry.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace mayag::platform {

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
    Vec2        size{1024, 640};
    /// Optional outer-frame origin in physical screen pixels; ignored when unsupported.
    std::optional<Vec2> screen_position;
    /// the smallest the user can resize it to, logical px (0: the platform's floor)
    Vec2        min_size{};
    bool        resizable   = true;
    bool        decorated   = true;
    bool        transparent = false;
    bool        vsync       = true;
    Color<Srgb> background  = rgb<0x0B0D10>;
    /// A secondary window of an app that already has one: no app-level setup
    /// (activation, launch handshake), placed near the main window.
    bool        child       = false;
    /// macOS: ⌥ is Alt/Meta for the app (⌥b = Alt+b) instead of typing
    /// characters (⌥e ´ then e = é, ⌥2 = ™). Off is the Mac convention;
    /// terminals offer it for readline/emacs. ⌥ with keys that type nothing
    /// (arrows, Delete) is Alt either way.
    bool        option_as_alt = false;
};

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
