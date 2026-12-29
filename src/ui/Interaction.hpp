#pragma once

#include "ui/Motion.hpp"
#include "imgui.h"

#include <array>

namespace monosect::ui {

// Use native widgets for focus, keyboard, disabled states and hit testing.
// Track only controls under interaction, never one entry per list or log row.
class Interaction {
public:
    void begin(double now, bool enabled) {
        now_ = now;
        enabled_ = enabled;
        moving_ = false;
        if (!enabled) { hover_ = {}; }
    }

    bool moving() const { return moving_; }

    float move(Transition& transition, float to, double seconds) {
        transition.move(to, now_, enabled_ ? seconds : 0);
        moving_ |= transition.active(now_);
        return transition.value(now_);
    }

    bool button(const char* label, ImVec2 size = {}) {
        return control(label, ImGuiCol_Button, ImGuiCol_ButtonHovered, [&] { return ImGui::Button(label, size); });
    }

    bool checkbox(const char* label, bool* checked) {
        return control(label, ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, [&] { return ImGui::Checkbox(label, checked); });
    }

    ImU32 splitter(bool active, bool hovered) {
        const auto id = ImGui::GetItemID();
        track(id, active || hovered);
        return ImGui::GetColorU32(blend(ImGuiCol_Separator, ImGuiCol_SeparatorHovered,
                                         active || (!enabled_ && hovered) ? 1.0f : amount(id)));
    }

    void busy(const char* label) {
        const float fraction = enabled_ ? -static_cast<float>(1.0 + std::fmod(now_, 1.0)) : 0.0f;
        ImGui::ProgressBar(fraction, ImVec2(-1, 0), label);
    }

    float progress(float actual) {
        const float shown = fill_.sample(actual, now_, enabled_);
        moving_ |= fill_.active(now_);
        return shown;
    }

    void resetProgress() { fill_.reset(); }

    // Fade content without displacing the controls or changing their bounds.
    float reveal(Transition& fade, bool entering) {
        if (!entering && fade.target() == 0) { fade.reset(1); }
        if (entering && enabled_) { fade.reset(0.76f); }
        fade.move(1, now_, enabled_ ? 0.185 : 0);
        moving_ |= fade.active(now_);
        return ImGui::GetStyle().Alpha * fade.value(now_);
    }

private:
    struct Hover {
        ImGuiID id = 0;
        Transition fade;
        int frame = 0;
    };

    static ImVec4 blend(ImGuiCol base, ImGuiCol over, float t) {
        const auto& a = ImGui::GetStyleColorVec4(base);
        const auto& b = ImGui::GetStyleColorVec4(over);
        return {a.x + t * (b.x - a.x), a.y + t * (b.y - a.y),
                a.z + t * (b.z - a.z), a.w + t * (b.w - a.w)};
    }

    float amount(ImGuiID id) const {
        for (const auto& h : hover_) {
            if (h.id == id && h.frame >= ImGui::GetFrameCount() - 1) { return h.fade.value(now_); }
        }
        return 0;
    }

    void track(ImGuiID id, bool hovered) {
        if (!enabled_ || !id) { return; }
        const auto frame = ImGui::GetFrameCount();
        Hover* oldest = &hover_.front();
        for (auto& h : hover_) {
            if (h.id == id && h.frame >= frame - 1) {
                h.frame = frame;
                h.fade.move(hovered ? 1.0f : 0.0f, now_, 0.15);
                moving_ |= h.fade.active(now_);
                if (!hovered && !h.fade.active(now_)) { h = {}; }
                return;
            }
            if (h.frame < oldest->frame) { oldest = &h; }
        }
        if (hovered) {
            *oldest = {id, {}, frame};
            oldest->fade.move(1, now_, 0.15);
            moving_ = true;
        }
    }

    template<class Draw>
    bool control(const char* label, ImGuiCol base, ImGuiCol over, Draw draw) {
        if (!enabled_) { return draw(); }
        const auto id = ImGui::GetID(label);
        const auto color = blend(base, over, amount(id));
        ImGui::PushStyleColor(base, color);
        ImGui::PushStyleColor(over, color);
        const bool clicked = draw();
        ImGui::PopStyleColor(2);
        track(id, ImGui::IsItemHovered() || (ImGui::GetIO().NavVisible && ImGui::IsItemFocused()));
        return clicked;
    }

    std::array<Hover, 6> hover_{};
    ProgressFill fill_;
    double now_ = 0;
    bool moving_ = false;
    bool enabled_ = false;
};

} // namespace monosect::ui
