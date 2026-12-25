#pragma once

#include <algorithm>
#include <cmath>

namespace monosect::ui {

// Absolute time keeps a long wait, slow frame or hidden window from stretching
// the transition. Retarget from the displayed value, even on rapid reversals.
class Transition {
public:
    float value(double now) const {
        if (!active(now)) { return target_; }
        const float left = static_cast<float>(std::clamp((end_ - now) / duration_, 0.0, 1.0));
        return target_ + (from_ - target_) * left * left * left;
    }

    void move(float target, double now, double seconds) {
        if (seconds <= 0) { reset(target); return; }
        if (target == target_) { return; }
        from_ = value(now);
        target_ = target;
        duration_ = seconds;
        end_ = now + seconds;
    }

    void reset(float value) {
        target_ = from_ = value;
        duration_ = end_ = 0;
    }

    bool active(double now) const { return duration_ > 0 && now < end_; }
    float target() const { return target_; }

private:
    float from_ = 0;
    float target_ = 0;
    double duration_ = 0;
    double end_ = 0;
};

class ProgressFill {
public:
    float sample(float measured, double now, bool animate) {
        const float target = std::isfinite(measured) ? std::clamp(measured, 0.0f, 1.0f) : 0.0f;
        if (!animate || target < fill_.target() || target >= 1) {
            fill_.reset(target);
        } else {
            fill_.move(target, now, 0.22);
        }
        return fill_.value(now);
    }

    void reset() { fill_.reset(0); }
    bool active(double now) const { return fill_.active(now); }

private:
    Transition fill_;
};

} // namespace monosect::ui
