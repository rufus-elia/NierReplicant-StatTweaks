// Menu fonts. Segoe UI covers Western languages. When the game runs in Japanese, Chinese or Korean, the
// names read from the game need glyphs Segoe UI doesn't have, so the fonts Windows ships for those
// languages are merged in - the one for the game's language first, because the same Chinese character is
// drawn differently in each. `[Menu] font` in config.ini puts a font of the player's choice before them.

#include "Common.h"
#include <cstring>
#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "FontAtlas.h"

namespace st {
namespace {

constexpr uintptr_t RVA_GAME_LANGUAGE = 0x435B000;   // what the script function _GetGameLanguage reads
enum { LANG_JP = 1, LANG_ZH_CN = 7, LANG_ZH_TW = 8, LANG_KO = 9 };

float g_size = 18.0f, g_builtinSize = 13.0f;

bool ReadFont(const std::wstring& path, FontFile& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {};
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < 200LL * 1024 * 1024;
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size();
    }
    CloseHandle(h);
    if (!ok || !LooksLikeFont(out)) { out.clear(); return false; }
    return true;
}

std::wstring FontsDir() {
    wchar_t dir[MAX_PATH] = {};
    UINT n = GetWindowsDirectoryW(dir, MAX_PATH);
    return (n > 0 && n < MAX_PATH) ? std::wstring(dir) + L"\\Fonts\\" : std::wstring();
}

std::string Narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 1), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    s.resize(strlen(s.c_str()));
    return s;
}

std::vector<std::wstring> FallbackFonts(int lang) {
    const wchar_t* jp[] = {L"YuGothM.ttc", L"meiryo.ttc", L"msgothic.ttc"};
    const wchar_t* cn[] = {L"msyh.ttc", L"msyh.ttf", L"simsun.ttc"};
    const wchar_t* tw[] = {L"msjh.ttc", L"msjh.ttf", L"mingliu.ttc"};
    const wchar_t* ko[] = {L"malgun.ttf", L"gulim.ttc"};
    std::vector<std::wstring> out;
    const std::wstring dir = FontsDir();
    auto add = [&](auto& list) { for (const wchar_t* f : list) out.push_back(dir + f); };
    if (lang == LANG_ZH_CN)      { add(cn); add(tw); add(jp); add(ko); }
    else if (lang == LANG_ZH_TW) { add(tw); add(cn); add(jp); add(ko); }
    else if (lang == LANG_KO)    { add(ko); add(jp); add(cn); add(tw); }
    else                         { add(jp); add(cn); add(tw); add(ko); }
    return out;
}

} // namespace

int GameLanguage() { return *reinterpret_cast<const volatile int32_t*>(exeBase + RVA_GAME_LANGUAGE); }

// Start-up: just the base font.
void InitMenuFont(float scale) {
    g_size = 18.0f * scale;
    g_builtinSize = 13.0f * scale;
    FontFile base;
    ReadFont(FontsDir() + L"segoeui.ttf", base);
    if (!BuildFontAtlas(ImGui::GetIO().Fonts, {&base}, g_size, g_builtinSize, {}))
        BuildFontAtlas(ImGui::GetIO().Fonts, {nullptr}, g_size, g_builtinSize, {});
}

// Makes sure every character in `text` can be drawn. Does nothing if the current font already covers it,
// which is always the case for English. Render thread only, between frames (never inside NewFrame/Render).
void EnsureMenuGlyphs(const std::string& text) {
    std::set<unsigned> chars;
    CollectChars(text, chars);
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    if (chars.empty() || CountMissing(atlas, chars) == 0) return;

    std::vector<std::wstring> candidates;
    const std::wstring custom = MenuFontSetting();
    if (!custom.empty()) candidates.push_back(custom);
    for (auto& f : FallbackFonts(GameLanguage())) candidates.push_back(f);

    FontFile base;
    ReadFont(FontsDir() + L"segoeui.ttf", base);
    std::vector<FontFile> files;                    // loaded fallback fonts that turned out to be useful
    files.reserve(candidates.size());
    std::string used;
    auto build = [&]() {
        std::vector<const FontFile*> fonts{&base};
        for (auto& f : files) fonts.push_back(&f);
        return BuildFontAtlas(atlas, fonts, g_size, g_builtinSize, chars);
    };
    bool good = build();
    int missing = good ? CountMissing(atlas, chars) : static_cast<int>(chars.size());
    for (size_t i = 0; i < candidates.size() && missing > 0; ++i) {
        FontFile f;
        if (!ReadFont(candidates[i], f)) {
            if (i == 0 && !custom.empty())
                Log(LT_LOG_WARNING, "Menu: can't use the font from config.ini: %s", Narrow(custom).c_str());
            continue;
        }
        files.push_back(std::move(f));
        bool ok = build();
        int now = ok ? CountMissing(atlas, chars) : missing;
        if (ok && now < missing) {
            missing = now;
            good = true;
            used += (used.empty() ? "" : ", ") + Narrow(candidates[i].substr(candidates[i].find_last_of(L"\\/") + 1));
        } else {
            files.pop_back();                       // unreadable or no help: leave it out again
            good = build();
        }
    }
    if (!good) BuildFontAtlas(atlas, {nullptr}, g_size, g_builtinSize, {});
    ImGui_ImplDX11_InvalidateDeviceObjects();       // the next NewFrame uploads the new texture
    Log(missing ? LT_LOG_WARNING : LT_LOG_INFO,
        "Menu: font extended for game language %d: %d extra characters from %s, %d missing, atlas %dx%d", GameLanguage(),
        static_cast<int>(chars.size()) - missing, used.empty() ? "nothing" : used.c_str(), missing, atlas->TexWidth,
        atlas->TexHeight);
}

} // namespace st
