#pragma once
// Remastered Look (modern addition): front-end text drawn in TrueType faces close to the native bitmap fonts
// (Verdana, Bookman Old Style), rasterised at the window's resolution instead of stretched 640x480 glyphs.
// Line breaks, alignment and line spacing still follow the native font's metrics, so pages lay out exactly as
// in the original; each glyph takes the native atlas's colour for its height, so tinted faces keep their
// gradient. Faces without a TrueType match (elgar, debug) stay native.
#include "remaster_tuning.hpp"
#include "sacrifice/hud.hpp"
#include "sacrifice/native_font.hpp"
#include <imgui.h>
#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace sacrifice {
// What the native atlas looks like: where its capitals sit in a cell and its average colour by cell row.
struct NativeFontLook {
    float cap_top{}, baseline{}; // Cell rows: the top of 'H' and the bottom edge of 'H'.
    std::vector<std::array<float, 3>> rows;
    bool valid{};
};
inline NativeFontLook measure_native_font(const NativeFont& font, const Image& atlas) {
    NativeFontLook look;
    const auto cell = [&](unsigned char c, int x, int y) {
        const auto left = (c & 15) * font.cell_width, top = (c >> 4) * font.cell_height;
        return atlas.rgba[static_cast<std::size_t>(top + y) * atlas.width + static_cast<std::size_t>(left + x)];
    };
    int first = -1, last = -1;
    for (int y = 0; y < font.cell_height; ++y)
        for (int x = 0; x < font.cell_width; ++x)
            if (cell('H', x, y) >> 24 >= 128) {
                if (first < 0)
                    first = y;
                last = y;
            }
    if (first < 0)
        return look;
    look.cap_top = static_cast<float>(first);
    look.baseline = static_cast<float>(last + 1);
    std::vector<std::array<double, 4>> sums(static_cast<std::size_t>(font.cell_height));
    for (unsigned char c = '0'; c <= 'z'; ++c)
        for (int y = 0; y < font.cell_height; ++y)
            for (int x = 0; x < font.cell_width; ++x) {
                const auto pixel = cell(c, x, y);
                // Weighted towards bright pixels: the glyph fill, not its dark outline.
                const double luma = ((pixel & 255) * .299 + (pixel >> 8 & 255) * .587 + (pixel >> 16 & 255) * .114) / 255;
                const double alpha = (pixel >> 24) / 255.0 * luma * luma * luma;
                auto& sum = sums[static_cast<std::size_t>(y)];
                sum[0] += (pixel & 255) * alpha;
                sum[1] += (pixel >> 8 & 255) * alpha;
                sum[2] += (pixel >> 16 & 255) * alpha;
                sum[3] += alpha;
            }
    look.rows.resize(sums.size(), {1, 1, 1});
    std::array<float, 3> carry{1, 1, 1};
    bool seen = false;
    for (std::size_t y = 0; y < sums.size(); ++y)
        if (sums[y][3] > .5) {
            carry = {static_cast<float>(sums[y][0] / sums[y][3] / 255), static_cast<float>(sums[y][1] / sums[y][3] / 255),
                     static_cast<float>(sums[y][2] / sums[y][3] / 255)};
            if (!seen) // Rows above the first lit one take its colour.
                for (std::size_t k = 0; k < y; ++k)
                    look.rows[k] = carry;
            seen = true;
            look.rows[y] = carry;
        } else {
            look.rows[y] = carry;
        }
    // Scale the brightest row to full intensity: the atlas is a colour ramp and the tint does the rest.
    float peak = 0;
    for (const auto& row : look.rows)
        peak = std::max({peak, row[0], row[1], row[2]});
    if (peak > 0)
        for (auto& row : look.rows)
            for (auto& channel : row)
                channel /= peak;
    look.valid = true;
    return look;
}

class ModernText {
  public:
    // Before ImGui::NewFrame. Keeps ImGui's own default font first, so the inspector's text is unchanged.
    void load() {
        if (loaded_)
            return;
        loaded_ = true;
        auto& fonts = *ImGui::GetIO().Fonts;
        if (fonts.Fonts.empty())
            fonts.AddFontDefault();
        const auto folder = windows_fonts();
        const auto add = [&](std::initializer_list<const char*> names) -> ImFont* {
            for (const auto* name : names) {
                const auto path = folder / name;
                std::error_code error;
                if (std::filesystem::is_regular_file(path, error))
                    if (auto* font = fonts.AddFontFromFileTTF(path.string().c_str(), 16))
                        return font;
            }
            return nullptr;
        };
        verdana_ = add({"verdana.ttf", "tahoma.ttf", "segoeui.ttf"});
        bookman_ = add({"BOOKOS.TTF", "georgia.ttf", "pala.ttf", "times.ttf"});
    }
    // Draws `text` where NativeFont::layout would, in `box` (logical pixels, multiplied by `scale` on screen).
    // Returns false when the face has no TrueType match, so the caller draws it natively.
    bool draw(ImDrawList& list, const NativeFont& native, const NativeFontLook& look, HudRect box, ImU32 tint,
              unsigned alignment, std::string_view text, float scale) {
        auto* font = face(native.face ? native.face->name : std::string_view{});
        if (!font || !look.valid || scale <= 0)
            return false;
        // Size the face so its capitals are as tall as the native ones, at the screen's resolution.
        const float cap_logical = (look.baseline - look.cap_top) * tuning::menu_text_size;
        const float size = std::round(cap_logical * scale / cap_ratio(font) * 4) / 4;
        auto* baked = font->GetFontBaked(size);
        const auto* h = baked ? baked->FindGlyph('H') : nullptr;
        if (!h)
            return false;
        const float alpha = static_cast<float>(tint >> 24 & 255) / 255;
        const ImU32 shadow = IM_COL32(0, 0, 0, static_cast<int>(150 * alpha));
        const float shadow_offset = std::max(1.0f, std::round(scale * .6f));
        float line_y = box.origin.y;
        while (!text.empty()) {
            const auto [count, skip] = native.line(text, static_cast<int>(box.size.x));
            if (count <= 0 && skip <= 0)
                break;
            const auto row = codepoints(text.substr(0, static_cast<std::size_t>(std::max(count, 0))));
            float advance = 0;
            for (const auto code : row)
                if (const auto* glyph = baked->FindGlyph(code))
                    advance += glyph->AdvanceX;
            const float width = advance / scale;
            float left = box.origin.x;
            if (alignment & 1)
                left = box.origin.x + std::floor(box.size.x / 2 - width / 2);
            else if (alignment & 2)
                left = box.origin.x + box.size.x - width;
            // The native glyph cell starts at line_y - baseline - .5; its capitals at cap_top below that.
            const float cell_top = line_y - static_cast<float>(native.face->baseline) - .5f;
            const float cap_y = std::round((cell_top + look.cap_top) * scale);
            const float x = std::round(left * scale), y = cap_y - h->Y0;
            // The native atlas's colour at a screen height, times the tint (the ramp is per cell row).
            const auto colour_at = [&](float screen_y) {
                const float cell_row = look.cap_top + (screen_y - cap_y) / scale / tuning::menu_text_size;
                const auto ramp = row_colour(look, cell_row);
                return IM_COL32(channel(ramp[0], tint & 255), channel(ramp[1], tint >> 8 & 255),
                                channel(ramp[2], tint >> 16 & 255), tint >> 24 & 255);
            };
            list.PushTexture(font->OwnerAtlas->TexRef);
            emit(list, *baked, row, x + shadow_offset, y + shadow_offset, scale, [&](float) { return shadow; }, 0);
            // Bands one native row apart, so the atlas's bevel (light middle, darker edges) shows.
            const float band = scale * tuning::menu_text_size;
            emit(list, *baked, row, x, y, scale, colour_at, band, cap_y + band * .5f);
            list.PopTexture();
            text.remove_prefix(std::min(text.size(), static_cast<std::size_t>(std::max(skip, 0))));
            line_y += static_cast<float>(native.line_height());
            if (line_y >= box.origin.y + box.size.y)
                break;
        }
        return true;
    }

  private:
    // Glyph quads at (x, y) in screen pixels, split into horizontal bands `band` apart from `origin` (band 0:
    // one quad) and
    // coloured by `colour(y)` at each band edge, then brought back to logical pixels (the page scale
    // multiplies every vertex afterwards).
    template <class Colour>
    static void emit(ImDrawList& list, ImFontBaked& baked, const std::vector<ImWchar>& row, float x, float y,
                     float scale, Colour&& colour, float band, float origin = 0) {
        for (const auto code : row) {
            const auto* glyph = baked.FindGlyph(code);
            if (!glyph)
                continue;
            if (glyph->Visible) {
                const float x0 = x + glyph->X0, x1 = x + glyph->X1, top = y + glyph->Y0, bottom = y + glyph->Y1;
                std::vector<float> cuts{top};
                if (band > 0)
                    for (float at = origin + std::floor((top - origin) / band + 1) * band; at < bottom - .01f; at += band)
                        cuts.push_back(at);
                cuts.push_back(bottom);
                const auto bands = static_cast<int>(cuts.size() - 1);
                list.PrimReserve(bands * 6, bands * 4);
                for (int k = 0; k < bands; ++k) {
                    const float a = cuts[static_cast<std::size_t>(k)], b = cuts[static_cast<std::size_t>(k) + 1];
                    const float va = glyph->V0 + (glyph->V1 - glyph->V0) * (a - top) / (bottom - top),
                                vb = glyph->V0 + (glyph->V1 - glyph->V0) * (b - top) / (bottom - top);
                    const auto base = static_cast<ImDrawIdx>(list._VtxCurrentIdx);
                    const ImU32 ca = colour(a), cb = colour(b);
                    list.PrimWriteVtx({x0 / scale, a / scale}, {glyph->U0, va}, ca);
                    list.PrimWriteVtx({x1 / scale, a / scale}, {glyph->U1, va}, ca);
                    list.PrimWriteVtx({x1 / scale, b / scale}, {glyph->U1, vb}, cb);
                    list.PrimWriteVtx({x0 / scale, b / scale}, {glyph->U0, vb}, cb);
                    for (const int index : {0, 1, 2, 0, 2, 3})
                        list.PrimWriteIdx(static_cast<ImDrawIdx>(base + index));
                }
            }
            x += glyph->AdvanceX;
        }
    }
    static std::filesystem::path windows_fonts() {
        wchar_t folder[MAX_PATH]{};
        const auto length = GetWindowsDirectoryW(folder, MAX_PATH);
        return std::filesystem::path(std::wstring(folder, length)) / "Fonts";
    }
    ImFont* face(std::string_view name) const {
        if (name == "verdana" || name == "verdanacolor")
            return verdana_;
        if (name == "bookman")
            return bookman_;
        return nullptr;
    }
    float cap_ratio(ImFont* font) {
        auto& ratio = font == verdana_ ? verdana_cap_ : bookman_cap_;
        if (ratio <= 0) {
            ratio = .72f;
            if (auto* baked = font->GetFontBaked(64))
                if (const auto* h = baked->FindGlyph('H'); h && h->Y1 > h->Y0)
                    ratio = (h->Y1 - h->Y0) / 64;
        }
        return ratio;
    }
    static std::array<float, 3> row_colour(const NativeFontLook& look, float row) {
        if (look.rows.empty())
            return {1, 1, 1};
        const float at = std::clamp(row - .5f, 0.f, static_cast<float>(look.rows.size() - 1));
        const auto low = static_cast<std::size_t>(at);
        const auto high = std::min(low + 1, look.rows.size() - 1);
        const float t = at - static_cast<float>(low);
        return {look.rows[low][0] + (look.rows[high][0] - look.rows[low][0]) * t,
                look.rows[low][1] + (look.rows[high][1] - look.rows[low][1]) * t,
                look.rows[low][2] + (look.rows[high][2] - look.rows[low][2]) * t};
    }
    static int channel(float ramp, unsigned tint) {
        return static_cast<int>(std::clamp(ramp * static_cast<float>(tint) + .5f, 0.f, 255.f));
    }
    // Native strings are Windows-1252.
    static std::vector<ImWchar> codepoints(std::string_view text) {
        static constexpr std::array<char16_t, 32> high{
            0x20ac, 0x81,   0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021, 0x02c6, 0x2030, 0x0160,
            0x2039, 0x0152, 0x8d,   0x017d, 0x8f,   0x90,   0x2018, 0x2019, 0x201c, 0x201d, 0x2022,
            0x2013, 0x2014, 0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x9d,   0x017e, 0x0178};
        std::vector<ImWchar> out;
        out.reserve(text.size());
        for (const char ch : text) {
            const auto byte = static_cast<unsigned char>(ch);
            out.push_back(static_cast<ImWchar>(byte >= 0x80 && byte < 0xa0 ? high[byte - 0x80] : byte));
        }
        return out;
    }
    bool loaded_{};
    ImFont *verdana_{}, *bookman_{};
    float verdana_cap_{}, bookman_cap_{};
};
} // namespace sacrifice
