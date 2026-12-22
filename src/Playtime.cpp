// Playtime editor.
//
// The save's playtime is a double, in seconds, at save+0x4A0 (exe+0x4374EC0). The game adds the frame
// time to it (exe+0x406241) and the scripts read it through _GetPlayTime / _GetPlayTimeHour / Min / Sec.
// The "Lightspeed Fighter" achievement (finish within 15 hours) is checked once, by script B_ENDING_01
// when the clear data is saved after Ending A:  if _GetPlayTimeHour() < 15 then _UnlockAchievement(30).
// Which ending plays is decided per save: game flag 918 off -> Ending A (script B_CASTLE_FIELD_04).
// Game flags are a bit array at save+0x500 (exe+0x3B0B90).
//
// The write happens on the game thread, only while a save is loaded, and is dropped if the game starts
// loading before it was applied - so it can never end up in a different save.

#include "Common.h"
#include <cmath>
#include "imgui.h"

namespace st {
namespace {

constexpr uintptr_t RVA_LOADING_FLAG = 0x4B1C9B4;
constexpr size_t OFF_PLAYTIME = 0x4A0;
constexpr size_t OFF_FLAGS    = 0x500;
constexpr int    FLAG_ENDING_A_CLEARED = 918;
constexpr double LIGHTSPEED_SECONDS = 15.0 * 3600.0;
constexpr int    MAX_HOURS = 999;             // the game's own display stops at 999:59:59

std::atomic<bool> g_pending{false};
std::atomic<int>  g_target{0};                // seconds
ULONGLONG         g_queuedAt = 0;
int               g_hours = -1, g_minutes = 0;

double* PlaytimePtr() { return reinterpret_cast<double*>(exeBase + RVA_SAVE_DATA + OFF_PLAYTIME); }

double Playtime() {
    double t = *PlaytimePtr();
    return (std::isfinite(t) && t > 0) ? t : 0.0;
}

bool GameFlag(int n) {
    const uint64_t* words = reinterpret_cast<const uint64_t*>(exeBase + RVA_SAVE_DATA + OFF_FLAGS);
    return (words[n >> 6] >> (n & 63)) & 1;
}

void PlaytimeTask(void*) {
    if (!GameInPlay() || !g_pending.exchange(false)) return;
    int before = static_cast<int>(Playtime());
    int want = g_target;
    *PlaytimePtr() = static_cast<double>(want);
    Log(LT_LOG_INFO, "Playtime: %d:%02d:%02d -> %d:%02d:%02d", before / 3600, before / 60 % 60, before % 60,
        want / 3600, want / 60 % 60, want % 60);
}

int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

} // namespace

// Called every frame from the overlay (render thread).
void PumpPlaytime() {
    if (*reinterpret_cast<const volatile uint8_t*>(exeBase + RVA_LOADING_FLAG)) {
        g_hours = -1;                         // another save may be loading: start from its own time
        if (g_pending.exchange(false)) Log(LT_LOG_WARNING, "Playtime: change cancelled (the game started loading)");
        return;
    }
    if (!g_pending) return;
    ULONGLONG now = GetTickCount64();
    if (now - g_queuedAt < 500) return;       // Lunar Tear drops tasks while the game is paused
    g_queuedAt = now;
    api->QueuePhaseUpdateTask(handle, PlaytimeTask, nullptr);
}

void DrawPlaytime() {
    if (!GameInPlay()) {
        g_hours = -1;                         // start from the next save's own time
        ImGui::TextDisabled("Load your save first.");
        return;
    }
    int t = static_cast<int>(Playtime());
    if (g_hours < 0) { g_hours = ClampInt(t / 3600, 0, MAX_HOURS); g_minutes = t / 60 % 60; }
    ImGui::Text("Playtime of this save: %d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);

    float w = ImGui::GetFontSize() * 6.5f;
    ImGui::SetNextItemWidth(w);
    ImGui::InputInt("h", &g_hours, 1, 5);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(w);
    ImGui::InputInt("min", &g_minutes, 1, 10);
    g_hours = ClampInt(g_hours, 0, MAX_HOURS);
    g_minutes = ClampInt(g_minutes, 0, 59);
    ImGui::SameLine();
    if (ImGui::Button("Set playtime")) {
        g_target = g_hours * 3600 + g_minutes * 60;
        g_queuedAt = 0;
        g_pending = true;
    }

    if (GameFlag(FLAG_ENDING_A_CLEARED))
        ImGui::TextWrapped("Lightspeed Fighter (Ending A within 15 hours): this save is already past Ending A, "
                           "so it can't unlock here. Use a save from before Ending A.");
    else if (Playtime() < LIGHTSPEED_SECONDS)
        ImGui::TextWrapped("Lightspeed Fighter (Ending A within 15 hours): on track - this save leads to "
                           "Ending A and is under 15 hours.");
    else
        ImGui::TextWrapped("Lightspeed Fighter (Ending A within 15 hours): this save leads to Ending A, "
                           "but it's over 15 hours.");
    if (g_pending) ImGui::TextDisabled("applying... (needs the game unpaused)");
    else ImGui::TextDisabled("Kept the next time you save the game.");
}

} // namespace st
