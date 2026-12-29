#pragma once

#include "ui/Appearance.hpp"
#include "ui/Interaction.hpp"

#include <algorithm>
#include <cmath>

namespace monosect::ui {

enum class Symbol { Mark, Split, Merge, Sliders, Menu, Plus, Folder };

inline void drawSymbol(Symbol symbol, ImVec2 center, float size, ImU32 color) {
    auto* draw = ImGui::GetWindowDrawList();
    const float unit = size / 20;
    const auto point = [&](float x, float y) { return ImVec2{center.x + x * unit, center.y + y * unit}; };
    const auto line = [&](float x1, float y1, float x2, float y2) {
        draw->AddLine(point(x1, y1), point(x2, y2), color, std::max(1.5f, unit * 1.8f));
    };
    switch (symbol) {
        case Symbol::Mark:
            draw->AddRectFilled(point(-10, -10), point(-0.6f, 10), color);
            draw->AddRectFilled(point(0.6f, -10), point(10, 10), color);
            break;
        case Symbol::Split:
        case Symbol::Merge: {
            const bool split = symbol == Symbol::Split;
            for (const int side : {-1, 1}) {
                const float x = side * (split ? 8.f : 1.5f);
                const float tail = side * (split ? 2.f : 8.5f);
                line(tail, 0, x, 0);
                line(x, 0, x + (tail - x) * 0.56f, -3.8f);
                line(x, 0, x + (tail - x) * 0.56f, 3.8f);
            }
            break;
        }
        case Symbol::Sliders:
            for (const int sign : {-1, 1}) {
                const float y = sign * 4.f;
                line(-8, y, -3 * sign - 2, y);
                line(-3 * sign + 2, y, 8, y);
                draw->AddCircle(point(-3 * sign, y), unit * 2.25f, color, 12, unit * 1.7f);
            }
            break;
        case Symbol::Menu:
            for (int x : {-6, 0, 6}) { draw->AddCircleFilled(point(x, 0), unit * 1.65f, color); }
            break;
        case Symbol::Plus:
            line(0, -7, 0, 7);
            line(-7, 0, 7, 0);
            break;
        case Symbol::Folder:
            draw->PathLineTo(point(-8, -6));
            draw->PathLineTo(point(-2, -6));
            draw->PathLineTo(point(0, -3.5f));
            draw->PathLineTo(point(8, -3.5f));
            draw->PathLineTo(point(8, 6));
            draw->PathLineTo(point(-8, 6));
            draw->PathStroke(color, ImDrawFlags_Closed, 1.65f * unit);
            break;
    }
}

// Preserve ImGui's keyboard navigation, focus ring and enabled state on every
// custom control. Decoration is drawn inside the native button's rectangle.
inline bool iconButton(Interaction& motion, const char* id, const char* title, Symbol icon, ImVec2 size,
                       bool selected = false, const char* tooltip = nullptr) {
    const float unit = ImGui::GetFontSize();
    ImGui::PushStyleColor(ImGuiCol_Button, Appearance::rgb(selected ? 0x2D3C55 : 0x222326));
    const bool pressed = motion.button(id, size);
    ImGui::PopStyleColor();
    const auto p = ImGui::GetItemRectMin();
    const auto color = ImGui::GetColorU32(selected ? Appearance::rgb(Appearance::accent)
                                                  : ImGui::GetStyleColorVec4(ImGuiCol_Text));
    const float width = title ? ImGui::CalcTextSize(title).x + 1.45f * unit : unit;
    const float x = p.x + (size.x - width) * 0.5f;
    drawSymbol(icon, {x + unit * 0.5f, p.y + size.y * 0.5f}, 1.05f * unit, color);
    if (title) {
        ImGui::GetWindowDrawList()->AddText({x + 1.45f * unit, p.y + (size.y - unit) * 0.5f}, color, title);
    }
    if (tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) { ImGui::SetTooltip("%s", tooltip); }
    return pressed;
}

inline bool primaryButton(Interaction& motion, const char* label, ImVec2 size, ImFont* font) {
    ImGui::PushFont(font);
    ImGui::PushStyleColor(ImGuiCol_Button, Appearance::rgb(0xF4F5F7));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Appearance::rgb(0xDCE7FA));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Appearance::rgb(0xB9CEF2));
    ImGui::PushStyleColor(ImGuiCol_Text, Appearance::rgb(0x111214));
    const bool clicked = motion.button(label, size);
    ImGui::PopStyleColor(4);
    ImGui::PopFont();
    return clicked;
}

inline bool modeSwitch(Interaction& motion, Transition& slide, bool merging, float width, float height) {
    auto* draw = ImGui::GetWindowDrawList();
    const auto p = ImGui::GetCursorScreenPos();
    const float unit = ImGui::GetFontSize();
    const float inset = height * 0.09f;
    const float item = (width - 2 * inset) * 0.5f;
    const float position = motion.move(slide, merging ? 1.0f : 0.0f, 0.215);
    const float x = p.x + inset + position * item;
    const float mid = p.y + height * 0.5f;
    draw->AddRectFilled(p, {p.x + width, p.y + height}, ImGui::GetColorU32(Appearance::rgb(0x242528)), height * 0.5f);
    draw->AddRect(p, {p.x + width, p.y + height}, ImGui::GetColorU32(Appearance::rgb(0x323337)), height * 0.5f);
    draw->AddRectFilled({x, p.y + inset}, {x + item, p.y + height - inset},
                        ImGui::GetColorU32(Appearance::rgb(0x484A50)), height * 0.5f - inset);
    bool next = merging;
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, height * 0.5f);
    for (int i = 0; i < 2; ++i) {
        const bool chosen = (i == 1) == merging;
        const auto start = p.x + inset + item * i;
        ImGui::SetCursorScreenPos({start, p.y + inset});
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{});
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Appearance::rgb(0xFFFFFF, 0.06f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, Appearance::rgb(0xFFFFFF, 0.12f));
        if (motion.button(i ? "##mode-merge" : "##mode-split", {item, height - 2 * inset})) { next = i == 1; }
        ImGui::PopStyleColor(3);
        const auto tint = ImGui::GetColorU32(Appearance::rgb(chosen || ImGui::IsItemHovered()
                                                             ? Appearance::ink : 0xBCBEC5));
        const auto* text = i ? "Merge" : "Split";
        const bool withIcon = item >= 4.8f * unit;
        const auto offset = withIcon ? 1.48f * unit : 0;
        const float left = start + (item - ImGui::CalcTextSize(text).x - offset) * 0.5f;
        if (withIcon) { drawSymbol(i ? Symbol::Merge : Symbol::Split, {left + 0.52f * unit, mid}, unit, tint); }
        draw->AddText({left + offset, mid - unit * 0.5f}, tint, text);
    }
    ImGui::PopStyleVar();
    return next;
}

// A stylized section of a waveform illustrates the active operation. Only the
// intro and mode transition request extra frames. No media is opened here.
inline void drawWaveform(ImVec2 center, float width, float height, float slide, float rise) {
    auto* draw = ImGui::GetWindowDrawList();
    const float half = width * 0.5f;
    const float step = half / 66;
    const float opening = (1.f - slide) * 3.2f * step;
    const auto tint = [&](int color, float strength) {
        return ImGui::GetColorU32(Appearance::rgb(color, strength * (0.45f + 0.55f * rise)));
    };
    const float axis = center.y;
    for (int side : {-1, 1}) {
        const int color = side < 0 ? 0xEEF3FF : 0x85AEFE;
        for (int n = 0; n < 66; ++n) {
            const float t = (n + 0.5f) / 66;
            const float x = center.x + side * (opening + t * (half - opening));
            const float sample = static_cast<float>(n * side);
            const float envelope = 0.62f + 0.26f * std::cos(0.27f * sample + 2.8f) +
                                   0.12f * std::sin(0.45f * sample + 1.1f);
            const float wave = 0.12f + 0.88f * std::abs(std::cos(1.94f * sample + 2) *
                                                       std::sin(1.52f * sample + 4.5f));
            const float falloff = 1 - t * t;
            const float extent = std::max(step * 0.24f, height * 0.42f * falloff * envelope * wave *
                                                        (0.4f + 0.6f * rise));
            const float alpha = (0.60f + 0.40f * wave) * falloff * falloff;
            draw->AddRectFilled({x - step * 0.24f, axis - extent}, {x + step * 0.24f, axis + extent},
                                tint(color, alpha), step * 0.24f);
            if (n % 4 == 0 && height > 70) {
                const float base = center.y + height * 0.47f;
                draw->AddLine({x, base}, {x, base + (n % 16 ? 0.45f : 1.25f) * step},
                              tint(color, 0.32f * falloff), 1);
            }
        }
    }
    const float cap = std::max(step, 2.f);
    const float top = center.y - height * 0.45f;
    const float bottom = center.y + height * 0.44f;
    const auto marker = tint(0xA6C5FF, 1.f);
    draw->AddLine({center.x, top}, {center.x, bottom}, marker, std::max(1.4f, step * 0.26f));
    draw->AddTriangleFilled({center.x - cap, top - cap * 0.55f}, {center.x + cap, top - cap * 0.55f},
                            {center.x, top + cap * 0.88f}, marker);
}

} // namespace monosect::ui
