#pragma once
// mayag::platform::TouchGestures -- fingers, as the events mayag has.
//
// Pure: touches and the time go in, events come out, and next() says when to
// look again. No clock, no thread and no platform in here, so what a finger
// does is tested without a phone.
//
//   tap                 a click (two or three close together: click_count)
//   drag                a precise scroll that follows the finger, along the
//                       one axis it began on (a slanted one: up and down);
//                       let go, it glides
//   touch a glide       stops it, and is not a tap (while it is seen to move)
//   hold                a press with click_count 2, kept while the finger is
//                       down: a terminal selects the word and drags by words
//   two fingers apart   ctrl + scroll, a step for every 8%: what zooms

#include "../core/event.hpp"
#include "../core/geometry.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace mayag::platform {

struct TouchInput {
    enum class Kind : std::uint8_t { down, move, up, cancel };
    struct Point { int id = -1; Vec2 at{}; };
    Kind   kind = Kind::cancel;
    int    id = -1;                  ///< the finger that came or left
    double time = 0.0;               ///< seconds, the clock tick() is given
    std::array<Point, 4> points{};   ///< every finger down (on up: the one leaving too)
    int    count = 0;
};

class TouchGestures {
  public:
    static constexpr float  kSlop = 8.0f;             ///< logical px before a touch is a drag
    static constexpr float  kCatchSlop = 4.0f;        ///< ... and before one put on a glide is seen to go a way
    static constexpr double kHold = 0.38;             ///< s of stillness before it is a hold
    static constexpr double kAgain = 0.30;            ///< s between the taps of a double tap
    static constexpr float  kAgainWithin = 28.0f;
    static constexpr float  kLeastGlide = 60.0f;      ///< px/s: slower than this just stops
    static constexpr float  kMostGlide = 9000.0f;
    static constexpr float  kCaught = 160.0f;         ///< px/s: slower, nobody sees it move, and a touch is a tap
    static constexpr double kGlideTau = 0.325;        ///< the glide's time constant, s
    static constexpr float  kPinchStep = 0.08f;       ///< of the distance, per zoom step

    /// The hold that just began (once): for a tick under the finger.
    [[nodiscard]] bool take_held() noexcept { return std::exchange(held_, false); }
    [[nodiscard]] bool gliding() const noexcept { return state_ == State::glide; }
    /// A glide that moves nothing any more is over: the next touch may be a tap.
    void rest() noexcept { if (state_ == State::glide) state_ = State::idle; }

    void feed(const TouchInput& in, std::vector<Event>& out) {
        switch (in.kind) {
            case TouchInput::Kind::down: down(in, out); break;
            case TouchInput::Kind::move: move(in, out); break;
            case TouchInput::Kind::up: up(in, out); break;
            case TouchInput::Kind::cancel: cancel(out); break;
        }
    }

    /// What time alone brings: a hold, the next step of a glide.
    void tick(double now, std::vector<Event>& out) {
        if (state_ == State::pressed && now - began_ >= kHold) {
            state_ = State::hold;
            held_ = true;
            out.emplace_back(MouseMove{start_, Vec2{}, Mods{}});
            out.emplace_back(MouseDown{start_, MouseButton::left, Mods{}, 2, now, 0});
        } else if (state_ == State::glide) {
            const double dt = now - glide_at_;
            if (dt <= 0.0) return;
            glide_at_ = now;
            // the exact distance of an exponential decay, whatever the step
            const float keep = static_cast<float>(std::exp(-dt / kGlideTau));
            const float far = static_cast<float>(kGlideTau) * (1.0f - keep);
            out.emplace_back(ScrollEvent{Vec2{speed_.x * far, speed_.y * far}, last_, Mods{}, true, true, false, {}, true});
            speed_ = Vec2{speed_.x * keep, speed_.y * keep};
            if (length(speed_) < kLeastGlide * 0.25f) state_ = State::idle;
        }
    }

    /// When tick() next has something to do; nothing: never by itself.
    /// `frame`: the display's refresh, a glide's step.
    [[nodiscard]] std::optional<double> next(double frame) const noexcept {
        if (state_ == State::pressed) return began_ + kHold;
        if (state_ == State::glide) return glide_at_ + frame;
        return std::nullopt;
    }

  private:
    enum class State : std::uint8_t { idle, pressed, drag, hold, pinch, glide, spent };
    struct Sample { double t; Vec2 at; };

    [[nodiscard]] static float length(Vec2 v) noexcept { return std::hypot(v.x, v.y); }
    [[nodiscard]] static const TouchInput::Point* find(const TouchInput& in, int id) noexcept {
        for (int i = 0; i < in.count; ++i)
            if (in.points[static_cast<std::size_t>(i)].id == id) return &in.points[static_cast<std::size_t>(i)];
        return nullptr;
    }

    void down(const TouchInput& in, std::vector<Event>& out) {
        if (in.count >= 2) {
            if (state_ == State::pressed || state_ == State::drag || state_ == State::spent) {
                if (state_ == State::drag) out.emplace_back(ScrollEvent{.position = start_, .precise = true, .ended = true, .touch = true});
                state_ = State::pinch;
                a_ = in.points[0].id;
                b_ = in.points[1].id;
                apart_ = std::max(1.0f, length(in.points[1].at - in.points[0].at));
            }
            return;
        }
        if (in.count < 1) return;
        const bool caught = state_ == State::glide && length(speed_) >= kCaught;
        // (its lift was never told: what the last finger did ends here)
        if (state_ == State::hold) out.emplace_back(MouseUp{last_, MouseButton::left, Mods{}});
        if (state_ == State::drag) out.emplace_back(ScrollEvent{.position = start_, .precise = true, .ended = true, .touch = true});
        finger_ = in.points[0].id;
        start_ = last_ = in.points[0].at;
        began_ = in.time;
        seen_ = 0;
        note(in.time, last_);
        // (a finger put on a glide stops it: it may drag on, but is no tap)
        state_ = caught ? State::drag : State::pressed;
        along_ = Axis::unknown;
        if (caught) speed_ = Vec2{};
    }

    void move(const TouchInput& in, std::vector<Event>& out) {
        if (state_ == State::pinch) {
            const auto* a = find(in, a_);
            const auto* b = find(in, b_);
            if (a == nullptr || b == nullptr) return;
            const float d = std::max(1.0f, length(b->at - a->at));
            const Vec2 mid{(a->at.x + b->at.x) * 0.5f, (a->at.y + b->at.y) * 0.5f};
            Mods ctrl{};
            ctrl.ctrl = true;
            for (int i = 0; i < 16 && d > apart_ * (1.0f + kPinchStep); ++i) {
                apart_ *= 1.0f + kPinchStep;
                out.emplace_back(ScrollEvent{Vec2{0.0f, 40.0f}, mid, ctrl, false, false});
            }
            for (int i = 0; i < 16 && d < apart_ / (1.0f + kPinchStep); ++i) {
                apart_ /= 1.0f + kPinchStep;
                out.emplace_back(ScrollEvent{Vec2{0.0f, -40.0f}, mid, ctrl, false, false});
            }
            return;
        }
        const auto* p = find(in, finger_);
        if (p == nullptr) return;
        if (state_ == State::hold) {
            out.emplace_back(MouseMove{p->at, p->at - last_, Mods{}});
            last_ = p->at;
            return;
        }
        if (state_ == State::pressed || (state_ == State::drag && along_ == Axis::unknown)) {
            const Vec2 gone = p->at - start_;
            const float far = length(gone), slop = state_ == State::pressed ? kSlop : kCatchSlop;
            if (far < slop) return;
            state_ = State::drag;
            along_ = std::abs(gone.x) >= std::abs(gone.y) * 1.4f ? Axis::x : Axis::y;
            // from where the slop ended, so what is dragged does not jump by it
            last_ = Vec2{start_.x + gone.x * (slop / far), start_.y + gone.y * (slop / far)};
        }
        if (state_ != State::drag) return;
        Vec2 d = p->at - last_;
        if (d.x == 0.0f && d.y == 0.0f) return;
        last_ = p->at;
        note(in.time, last_);
        if (along_ == Axis::y) d.x = 0.0f;
        if (along_ == Axis::x) d.y = 0.0f;
        out.emplace_back(ScrollEvent{d, start_, Mods{}, false, true, false, {}, true, p->at});   // (across its axis `d` is nothing, and `at` has moved)
    }

    void up(const TouchInput& in, std::vector<Event>& out) {
        if (state_ == State::pinch) {   // one finger is left: it does nothing more
            state_ = in.count > 1 ? State::spent : State::idle;
            return;
        }
        if (in.id != finger_ && in.count > 1) return;
        switch (state_) {
            case State::pressed: {
                const bool again = in.time - tapped_ <= kAgain && length(start_ - tapped_at_) <= kAgainWithin;
                taps_ = again ? taps_ % 3 + 1 : 1;
                tapped_ = in.time;
                tapped_at_ = start_;
                out.emplace_back(MouseMove{start_, Vec2{}, Mods{}});
                out.emplace_back(MouseDown{start_, MouseButton::left, Mods{}, taps_, in.time, 0});
                out.emplace_back(MouseUp{start_, MouseButton::left, Mods{}});
                state_ = State::idle;
                break;
            }
            case State::hold:
                out.emplace_back(MouseUp{last_, MouseButton::left, Mods{}});
                state_ = State::idle;
                break;
            case State::drag: {
                speed_ = speed(in.time);
                if (along_ == Axis::y) speed_.x = 0.0f;
                if (along_ == Axis::x) speed_.y = 0.0f;
                const float v = length(speed_);
                if (v > kMostGlide) speed_ = Vec2{speed_.x * kMostGlide / v, speed_.y * kMostGlide / v};
                out.emplace_back(ScrollEvent{.delta = {}, .position = start_, .precise = true, .ended = true, .velocity = v >= kLeastGlide ? speed_ : Vec2{}, .touch = true});
                state_ = v >= kLeastGlide ? State::glide : State::idle;
                glide_at_ = in.time;
                last_ = start_;   // (the glide is of what was under the finger first)
                break;
            }
            default: state_ = State::idle; break;
        }
    }

    void cancel(std::vector<Event>& out) {
        if (state_ == State::hold) out.emplace_back(MouseUp{last_, MouseButton::left, Mods{}, true});
        if (state_ == State::drag) out.emplace_back(ScrollEvent{.position = start_, .precise = true, .ended = true, .touch = true});
        state_ = State::idle;
    }

    void note(double t, Vec2 at) noexcept {
        samples_[seen_ % samples_.size()] = Sample{t, at};
        ++seen_;
    }
    /// Over the last 80 ms before `now`: a finger that rested first does not glide.
    [[nodiscard]] Vec2 speed(double now) const noexcept {
        const std::size_t n = std::min(seen_, samples_.size());
        if (n < 2) return {};
        const Sample& newest = samples_[(seen_ - 1) % samples_.size()];
        if (now - newest.t > 0.05) return {};
        const Sample* oldest = &newest;
        for (std::size_t i = 1; i < n; ++i) {
            const Sample& s = samples_[(seen_ - 1 - i) % samples_.size()];
            if (now - s.t > 0.08) break;
            oldest = &s;
        }
        const float dt = static_cast<float>(newest.t - oldest->t);
        if (dt < 0.004f) return {};
        return Vec2{(newest.at.x - oldest->at.x) / dt, (newest.at.y - oldest->at.y) / dt};
    }

    enum class Axis : std::uint8_t { unknown, x, y };
    State  state_ = State::idle;
    Axis   along_ = Axis::unknown;
    int    finger_ = -1, a_ = -1, b_ = -1;
    Vec2   start_{}, last_{}, speed_{}, tapped_at_{};
    double began_ = 0.0, glide_at_ = 0.0, tapped_ = -1.0;
    int    taps_ = 0;
    float  apart_ = 1.0f;
    bool   held_ = false;
    std::array<Sample, 12> samples_{};
    std::size_t seen_ = 0;
};

}  // namespace mayag::platform
