// macOS/Linux port of ui_draw.cpp: the menus' text rasterised with
// stb_truetype instead of GDI. It also answers the few GDI calls frontend.cpp
// and achievement_toast.cpp make around it (declared in
// src/platform/compat/windows.h), so they stay as they are:
// - AddFontMemResourceEx registers a font file by its names (the ones GDI
//   matches: family, full name, typographic family) and its weight;
// - CreateFontW(-px, ..., weight, ..., face) picks the registered font with
//   that name and the closest weight (else the first one, as GDI substitutes)
//   at an em of px pixels;
// - rasterise_text lays the string out as TextOutW does (whole-pixel advances,
//   no kerning, the cell's top at pad, the baseline tmAscent below it) and
//   gives its coverage. The metrics follow GDI's for TrueType fonts (the OS/2
//   table's win ascent and descent).
#include "ui_draw.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

namespace {

struct MemFont {
    std::vector<unsigned char> data;
    stbtt_fontinfo info{};
    std::vector<std::wstring> names;   // lower case
    int weight = FW_NORMAL;
    int win_ascent = 0, win_descent = 0, units_per_em = 1000;
};

std::mutex g_mutex;
std::vector<MemFont*> g_fonts;

std::wstring lower(std::wstring s) {
    for (wchar_t& c : s) c = wchar_t(std::towlower(wint_t(c)));
    return s;
}

// A name of the font's name table (Windows platform, Unicode, English), UTF-16BE
std::wstring name_string(const stbtt_fontinfo& info, int id) {
    int len = 0;
    const char* p = stbtt_GetFontNameString(&info, &len, STBTT_PLATFORM_ID_MICROSOFT, STBTT_MS_EID_UNICODE_BMP,
                                            STBTT_MS_LANG_ENGLISH, id);
    std::wstring s;
    for (int i = 0; p && i + 1 < len; i += 2) s += wchar_t((uint8_t(p[i]) << 8) | uint8_t(p[i + 1]));
    return s;
}

}  // namespace

struct HFONT__ {
    MemFont* font;
    float scale;
    int px;
};
struct HDC__ {};

HANDLE AddFontMemResourceEx(void* data, DWORD size, void*, DWORD* count) {
    if (count) *count = 0;
    if (!data || !size) return nullptr;
    auto* f = new MemFont;
    f->data.assign(static_cast<unsigned char*>(data), static_cast<unsigned char*>(data) + size);
    int offset = stbtt_GetFontOffsetForIndex(f->data.data(), 0);
    if (offset < 0 || !stbtt_InitFont(&f->info, f->data.data(), offset)) {
        delete f;
        return nullptr;
    }
    for (int id : {1, 4, 16, 6}) {   // family, full name, typographic family, PostScript name
        std::wstring n = lower(name_string(f->info, id));
        if (!n.empty()) f->names.push_back(n);
    }
    unsigned char* d = f->data.data();
    f->units_per_em = ttUSHORT(d + f->info.head + 18);
    if (uint32_t os2 = stbtt__find_table(f->data.data(), uint32_t(offset), "OS/2")) {
        f->weight = ttUSHORT(d + os2 + 4);        // usWeightClass
        f->win_ascent = ttUSHORT(d + os2 + 74);   // usWinAscent
        f->win_descent = ttUSHORT(d + os2 + 76);  // usWinDescent
    }
    if (!f->win_ascent && !f->win_descent) {   // (no OS/2 table: the hhea metrics)
        int asc = 0, desc = 0, gap = 0;
        stbtt_GetFontVMetrics(&f->info, &asc, &desc, &gap);
        f->win_ascent = asc, f->win_descent = -desc;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_fonts.push_back(f);
    if (count) *count = 1;
    return f;
}

BOOL RemoveFontMemResourceEx(HANDLE h) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = std::find(g_fonts.begin(), g_fonts.end(), static_cast<MemFont*>(h));
    if (it == g_fonts.end()) return FALSE;
    delete *it;
    g_fonts.erase(it);
    return TRUE;
}

HFONT CreateFontW(int height, int, int, int, int weight, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD, DWORD,
                  LPCWSTR face) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_fonts.empty()) return nullptr;
    std::wstring want = lower(face ? face : L"");
    MemFont* best = nullptr;
    int best_d = 1 << 30;
    for (MemFont* f : g_fonts) {
        if (std::find(f->names.begin(), f->names.end(), want) == f->names.end()) continue;
        int d = std::abs(f->weight - (weight ? weight : FW_NORMAL));
        if (d < best_d) best = f, best_d = d;
    }
    if (!best) best = g_fonts.front();   // (GDI substitutes another font too)
    int px = std::abs(height);
    if (px == 0) px = 16;
    // Negative height: the em in pixels. Positive: the cell (ascent + descent)
    float scale = height < 0 ? stbtt_ScaleForMappingEmToPixels(&best->info, float(px))
                             : float(px) / float(std::max(1, best->win_ascent + best->win_descent));
    return new HFONT__{best, scale, px};
}

HDC CreateCompatibleDC(HDC) { return new HDC__; }
BOOL DeleteDC(HDC dc) {
    delete dc;
    return TRUE;
}
// Only fonts are deleted this way here (frontend.cpp, achievement_toast.cpp)
BOOL DeleteObject(HGDIOBJ obj) {
    delete static_cast<HFONT__*>(obj);
    return TRUE;
}

namespace ui_draw {

std::vector<char> read_file(const std::string& path) {
    std::vector<char> data;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        data.resize(size_t(ftell(f)));
        fseek(f, 0, SEEK_SET);
        if (fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
        fclose(f);
    }
    return data;
}

TextRaster rasterise_text(HDC, HFONT font, const std::wstring& s, int pad) {
    TextRaster r;
    if (!font) return r;
    const stbtt_fontinfo& info = font->font->info;
    const float scale = font->scale;
    // The metrics GDI gives a TrueType font
    TEXTMETRICW& tm = r.tm;
    tm.tmAscent = LONG(std::lround(font->font->win_ascent * scale));
    tm.tmDescent = LONG(std::lround(font->font->win_descent * scale));
    tm.tmHeight = tm.tmAscent + tm.tmDescent;
    tm.tmInternalLeading = std::max<LONG>(0, tm.tmHeight - LONG(std::lround(font->font->units_per_em * scale)));
    tm.tmWeight = font->font->weight;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetFontBoundingBox(&info, &x0, &y0, &x1, &y1);
    tm.tmMaxCharWidth = LONG(std::lround((x1 - x0) * scale));
    int adv_x = 0, lsb = 0;
    stbtt_GetCodepointHMetrics(&info, 'x', &adv_x, &lsb);
    tm.tmAveCharWidth = LONG(std::lround(adv_x * scale));
    tm.tmFirstChar = 0x20, tm.tmLastChar = 0xFFFC, tm.tmDefaultChar = 0x1F, tm.tmBreakChar = 0x20;

    // Whole-pixel advances, as GDI's hinted widths; no kerning, as TextOutW
    std::vector<int> pen(s.size() + 1, 0);
    for (size_t i = 0; i < s.size(); i++) {
        int adv = 0, l = 0;
        stbtt_GetCodepointHMetrics(&info, int(s[i]), &adv, &l);
        pen[i + 1] = pen[i] + int(std::lround(adv * scale));
    }
    r.text_w = pen[s.size()];
    r.text_h = tm.tmHeight;
    r.w = r.text_w + 2 * pad;
    r.h = r.text_h + 2 * pad;
    if (r.w <= 0 || r.h <= 0) return r;
    r.a.assign(size_t(r.w) * r.h, 0);
    const int baseline = pad + tm.tmAscent;
    std::vector<unsigned char> glyph;
    for (size_t i = 0; i < s.size(); i++) {
        int gx0, gy0, gx1, gy1;
        stbtt_GetCodepointBitmapBox(&info, int(s[i]), scale, scale, &gx0, &gy0, &gx1, &gy1);
        int gw = gx1 - gx0, gh = gy1 - gy0;
        if (gw <= 0 || gh <= 0) continue;
        glyph.assign(size_t(gw) * gh, 0);
        stbtt_MakeCodepointBitmap(&info, glyph.data(), gw, gh, gw, scale, scale, int(s[i]));
        int ox = pad + pen[i] + gx0, oy = baseline + gy0;
        for (int y = 0; y < gh; y++) {
            int ty = oy + y;
            if (ty < 0 || ty >= r.h) continue;
            for (int x = 0; x < gw; x++) {
                int tx = ox + x;
                if (tx < 0 || tx >= r.w) continue;
                uint8_t& d = r.a[size_t(ty) * r.w + tx];
                d = uint8_t(std::min(255, d + glyph[size_t(y) * gw + x]));   // (touching glyphs add up)
            }
        }
    }
    return r;
}

}  // namespace ui_draw
