#pragma once
// mayag::platform::LatchLearner -- how long before a vblank a frame must be
// handed over to be on it: the program's own time, the GPU's and the
// compositor's together (pacing.hpp, rule 8). Pure arithmetic, tested by
// tests/test_pacing.cpp on simulated displays.

#include <algorithm>
#include <cstdint>
#include <utility>

namespace mayag::platform {

/// The margin, from what became of frames drawn for a vblank. Seconds.
///
/// It starts wide and narrows while frames make it; one that is late widens it
/// at once. Late is later than the display's own depth: some always show a
/// frame a refresh after the one it was ready for, which no margin mends.
class LatchLearner {
  public:
    [[nodiscard]] double margin(double period) const noexcept { return std::clamp(margin_, kLeast, widest(period)); }
    /// A frame handed over at `submit` for the vblank `target` was shown at `shown`.
    void frame(double target, double submit, double shown, double period) noexcept {
        const double lead = target - submit;
        if (period <= 0.0 || lead <= 0.0 || lead > period) return;
        const double off = (shown - target) / period;
        if (off < -0.5 || off > 8.0) return;   // (a clock that was wrong, or a stall)
        const int late = static_cast<int>(off + 0.5);
        const double now = margin(period);
        ++tried_;
        if (depth_ < 0 || late < depth_) { start_over(late); return; }   // shown sooner than was thought possible
        if (late > depth_) {
            ++missed_;
            narrowing_ = false;
            if (now < widest(period)) { stuck_ = 0; margin_ = std::max(now, lead) + 1e-3; }
            else if (++stuck_ >= 30) start_over(late);   // no margin helps: that is its depth now
            return;
        }
        stuck_ = 0;
        if (lead > now) return;   // drawn early: it says nothing of the margin
        margin_ = now - (narrowing_ ? now * 0.01 : 5e-6);
    }
    /// Frames that missed, of those judged.
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> misses() const noexcept { return {missed_, tried_}; }

  private:
    static constexpr double kLeast = 0.75e-3;
    [[nodiscard]] static double widest(double period) noexcept { return std::max(period * 0.75, kLeast); }
    void start_over(int depth) noexcept { depth_ = depth; margin_ = 1.0; narrowing_ = true; stuck_ = 0; }

    double margin_ = 1.0;        // (margin() bounds it)
    int    depth_ = -1;          ///< refreshes from the vblank a frame is ready for to the one that shows it; -1: not known
    int    stuck_ = 0;           ///< late frames in a row at the widest margin
    bool   narrowing_ = true;    ///< none was late yet: narrow fast
    std::uint64_t missed_ = 0, tried_ = 0;
};

}  // namespace mayag::platform
