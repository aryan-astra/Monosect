#pragma once

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace monosect::ui {

// Pixel values here are at 96 dpi. Reset before scaling so moving between
// monitors never compounds rounding errors.
struct Appearance {
    ImFont* body = nullptr;
    ImFont* strong = nullptr;
    ImFont* heading = nullptr;
    ImFont* title = nullptr;
    float scale = 0;

    static constexpr ImVec4 rgb(int color, float alpha = 1) {
        return {((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f, alpha};
    }

    static constexpr int background = 0x101112;
    static constexpr int surface = 0x191A1C;
    static constexpr int border = 0x303135;
    static constexpr int ink = 0xF6F6F7;
    static constexpr int subtle = 0xAAADB5;
    static constexpr int accent = 0x92BCFF;

    void reset(float factor, const std::filesystem::path& fontFolder) {
        scale = factor;
        auto& style = ImGui::GetStyle();
        style = ImGuiStyle{};
        ImGui::StyleColorsDark(&style);
        style.WindowRounding = 12;
        style.FrameRounding = 8;
        style.GrabRounding = 6;
        style.ScrollbarRounding = 10;
        style.PopupRounding = 10;
        style.ChildRounding = 14;
        style.WindowPadding = {18, 14};
        style.FramePadding = {11, 7};
        style.ItemSpacing = {9, 8};
        style.ItemInnerSpacing = {7, 5};
        style.CellPadding = {8, 6};
        style.ScrollbarSize = 11;
        style.GrabMinSize = 10;
        style.SeparatorTextBorderSize = 1;
        style.SeparatorTextPadding = {0, 5};
        style.DisabledAlpha = 0.55f;
        style.ScaleAllSizes(scale);
        auto* c = style.Colors;
        c[ImGuiCol_Text] = rgb(ink);
        c[ImGuiCol_TextDisabled] = rgb(subtle);
        c[ImGuiCol_WindowBg] = rgb(background);
        c[ImGuiCol_ChildBg] = rgb(surface);
        c[ImGuiCol_PopupBg] = rgb(0x222326);
        c[ImGuiCol_Border] = rgb(border);
        c[ImGuiCol_FrameBg] = rgb(0x292A2E);
        c[ImGuiCol_FrameBgHovered] = rgb(0x393B40);
        c[ImGuiCol_FrameBgActive] = rgb(0x484A50);
        c[ImGuiCol_CheckMark] = rgb(accent);
        c[ImGuiCol_NavCursor] = rgb(accent);
        c[ImGuiCol_TitleBg] = rgb(0x232427);
        c[ImGuiCol_TitleBgActive] = rgb(0x292A2D);
        c[ImGuiCol_MenuBarBg] = rgb(background);
        c[ImGuiCol_ScrollbarBg] = rgb(background, 0);
        c[ImGuiCol_ScrollbarGrab] = rgb(0x43454C);
        c[ImGuiCol_ScrollbarGrabHovered] = rgb(0x666971);
        c[ImGuiCol_ScrollbarGrabActive] = rgb(0x80838B);
        c[ImGuiCol_Button] = rgb(0x2F3034);
        c[ImGuiCol_ButtonHovered] = rgb(0x404248);
        c[ImGuiCol_ButtonActive] = rgb(0x505259);
        c[ImGuiCol_Header] = rgb(0x303641);
        c[ImGuiCol_HeaderHovered] = rgb(0x383B42);
        c[ImGuiCol_HeaderActive] = rgb(0x444956);
        c[ImGuiCol_Separator] = rgb(border);
        c[ImGuiCol_SeparatorHovered] = rgb(0x658BC9);
        c[ImGuiCol_SliderGrab] = rgb(accent);
        c[ImGuiCol_SliderGrabActive] = rgb(ink);
        c[ImGuiCol_PlotLines] = rgb(accent);
        c[ImGuiCol_PlotHistogram] = rgb(0x487AC6);
        c[ImGuiCol_TableHeaderBg] = rgb(0x252629);
        c[ImGuiCol_TableBorderStrong] = rgb(0x383A3E);
        c[ImGuiCol_TableBorderLight] = rgb(0x303135);
        c[ImGuiCol_TableRowBgAlt] = rgb(ink, 0.025f);
        c[ImGuiCol_TextSelectedBg] = rgb(0x548AE9, 0.42f);

        auto& io = ImGui::GetIO();
        io.FontDefault = nullptr;
        io.Fonts->Clear();
        // Latin, Greek, Cyrillic and punctuation cover the UI and common names.
        static constexpr ImWchar glyphs[] = {0x0020, 0x017F, 0x0370, 0x04FF, 0x2010, 0x2027, 0};
        static constexpr ImWchar titles[] = {0x0020, 0x007E, 0};
        const auto load = [&](const char* name, float pixels, const ImWchar* ranges, ImFont* fallback) {
            const auto file = fontFolder / name;
            std::error_code error;
            if (std::filesystem::is_regular_file(file, error)) {
                ImFontConfig config;
                config.OversampleH = 2;
                config.OversampleV = 1;
                if (auto* font = io.Fonts->AddFontFromFileTTF(file.string().c_str(), std::round(pixels * scale),
                                                              &config, ranges)) { return font; }
            }
            return fallback;
        };
        body = load("segoeui.ttf", 18, glyphs, nullptr);
        if (!body) {
            ImFontConfig config;
            config.SizePixels = std::round(16 * scale);
            body = io.Fonts->AddFontDefault(&config);
        }
        strong = load("seguisb.ttf", 18, glyphs, body);
        heading = load("seguisb.ttf", 24, glyphs, strong);
        title = load("seguisb.ttf", 42, titles, heading);
        io.FontDefault = body;
    }
};

} // namespace monosect::ui
