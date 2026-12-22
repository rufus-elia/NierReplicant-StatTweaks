// Builds the menu's font atlas: one base font plus fallback fonts for characters it doesn't have
// (Chinese, Japanese, Korean item names). Only the characters actually used are rasterized, so the
// atlas stays small. No Windows dependency, so it can be tested on its own.
#pragma once
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>
#include "imgui.h"

namespace st {

using FontFile = std::vector<uint8_t>;

// stb_truetype trusts the file, so check it first: a known signature, and every table inside the file.
// Rejects web fonts, renamed files and incomplete downloads.
inline bool LooksLikeFont(const FontFile& f) {
    const size_t size = f.size();
    if (size < 1024) return false;
    auto u16 = [&](size_t o) { return static_cast<uint32_t>(f[o] << 8 | f[o + 1]); };
    auto u32 = [&](size_t o) { return u16(o) << 16 | u16(o + 2); };
    size_t start = 0;
    if (!memcmp(f.data(), "ttcf", 4)) {                 // collection: use its first font, like stb does
        start = u32(12);
        if (start > size - 12) return false;
    }
    const uint8_t* p = f.data() + start;
    if (memcmp(p, "\0\1\0\0", 4) && memcmp(p, "OTTO", 4) && memcmp(p, "true", 4)) return false;
    const size_t tables = u16(start + 4);
    if (tables == 0 || start + 12 + tables * 16 > size) return false;
    int needed = 0;
    for (size_t i = 0; i < tables; ++i) {
        const size_t rec = start + 12 + i * 16;
        const size_t off = u32(rec + 8), len = u32(rec + 12);
        if (off > size || len > size - off) return false;
        for (const char* t : {"cmap", "head", "hhea", "hmtx", "maxp"}) if (!memcmp(&f[rec], t, 4)) ++needed;
    }
    return needed == 5;
}

// Adds every character above Latin-1 in a UTF-8 string (the base range already covers the rest).
inline void CollectChars(const std::string& utf8, std::set<unsigned>& out) {
    const char* s = utf8.c_str();
    const char* end = s + utf8.size();
    while (s < end) {
        unsigned c = static_cast<uint8_t>(*s);
        int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        if (s + n > end) break;
        if (n == 2) c = (c & 0x1F) << 6 | (s[1] & 0x3F);
        else if (n == 3) c = (c & 0x0F) << 12 | (s[1] & 0x3F) << 6 | (s[2] & 0x3F);
        else if (n == 4) c = 0;                                   // outside ImWchar16
        if (c > 0xFF && c < 0xFFFE) out.insert(c);
        s += n;
    }
}

inline int CountMissing(const ImFontAtlas* atlas, const std::set<unsigned>& chars) {
    if (atlas->Fonts.empty()) return static_cast<int>(chars.size());
    int n = 0;
    for (unsigned c : chars) if (!atlas->Fonts[0]->FindGlyphNoFallback(static_cast<ImWchar>(c))) ++n;
    return n;
}

// Rebuilds the atlas from scratch. `fonts[0]` is the base font (may be empty: ImGui's built-in font).
inline bool BuildFontAtlas(ImFontAtlas* atlas, const std::vector<const FontFile*>& fonts, float size, float builtinSize,
                           const std::set<unsigned>& chars) {
    ImVector<ImWchar> ranges;
    ImFontGlyphRangesBuilder b;
    b.AddRanges(atlas->GetGlyphRangesDefault());
    for (unsigned c : chars) b.AddChar(static_cast<ImWchar>(c));
    b.BuildRanges(&ranges);

    atlas->Clear();
    bool first = true;
    for (const FontFile* f : fonts) {
        ImFontConfig fc;
        fc.FontDataOwnedByAtlas = false;
        fc.MergeMode = !first;
        if (f && !f->empty()) {
            atlas->AddFontFromMemoryTTF(const_cast<uint8_t*>(f->data()), static_cast<int>(f->size()), size, &fc, ranges.Data);
        } else if (first) {
            fc.SizePixels = builtinSize;
            atlas->AddFontDefault(&fc);
        }
        first = false;
    }
    bool ok = atlas->Build();
    // The font files are only needed while building. Don't use ClearInputData() here: it also forgets where
    // the mouse cursor and line textures are, which every frame needs.
    for (ImFontConfig& fc : atlas->ConfigData) if (!fc.FontDataOwnedByAtlas) { fc.FontData = nullptr; fc.FontDataSize = 0; }
    return ok;
}

} // namespace st
