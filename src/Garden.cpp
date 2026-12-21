// Garden tools for the StatTweaks menu: grow now, go to seed, per-plot stage, never wither, max yield.
//
// How the game's garden works (2021-06-02 Steam exe, checked against farm_param and real saves):
//   15 plots (3 fields x 5) at save+0x998, 24 bytes each:
//     +0x00 s8  farm-table index (-1 = empty)      +0x01 u8  yield (set the first time it is ripe)
//     +0x04 u32 fertilizer (1 speed, 2 flowering, 3 bounty)
//     +0x08 u8  watering bits                       +0x0C f32 random size
//     +0x10 u64 planted time {u16 year, u8 month, day, hour, minute, second, 0} (game clock)
//   Farm table entry (exe+0x39E830 lookup): {u8 index, u32 seed, u32 crop, u8 type, a, b, c, d, e}
//     type 3 = flower. Hours: a, b (halved by speed fertilizer), c, d (doubled by flowering fertilizer).
//   Stage calc exe+0x3A1F80 (run when the garden loads): hours = exe+0x39E130(planted time)
//     stage 1 < a, 2 < a+b, 3 < a+b+c, 4 < a+b+c+d, else 5 (withered). Stage 4 sets the yield once
//     (exe+0x3A02E0) and exe+0x3A1AD0 updates the plant model.
//   Harvest exe+0x3A0450: flowers stage 3 -> 1 flower, flowers stage 4 -> seeds x yield,
//     other plants stage 4 -> crop x yield, stage 5 -> nothing (plot cleared).
//
// Everything here only moves a plant's planted time (and, for max yield, raises its yield byte), runs
// on the game thread, re-checks every change with the game's own hour calculation and undoes it if the
// result isn't the intended stage. While the garden is loaded it re-runs the game's own stage update.

#include "Common.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include "imgui.h"

namespace st {
namespace {

constexpr uintptr_t RVA_SAVE         = 0x4374A20;
constexpr uintptr_t RVA_FARM_MAN     = 0x43418C0;
constexpr uintptr_t RVA_FARM_TABLE   = 0x43409E0;
constexpr uintptr_t RVA_FARM_LOOKUP  = 0x39E830;   // bool(table, int index, FarmEntry* out)
constexpr uintptr_t RVA_HOURS_SINCE  = 0x39E130;   // float(u64 packed time)
constexpr uintptr_t RVA_GAME_NOW     = 0x3F21E0;   // bool(u64* packed)
constexpr uintptr_t RVA_STAGE_CALC   = 0x3A1F80;   // void(FarmMan*)
constexpr uintptr_t RVA_CROSSBREED   = 0x39F7C0;   // int(FarmMan*, field, plot, planted farm index) -> farm index
// Crossbreed tables inside the farm table object: linked lists of {u8 planted, u8 neighbour, u8 result,
// u8 chance%} nodes (next pointer at +8). Only exe+0x39F7C0 reads them (via exe+0x39E7F0 / exe+0x39E870).
constexpr size_t TAB_PAIR_HEAD = 0x668, TAB_PAIR_COUNT = 0x688;      // one neighbour
constexpr size_t TAB_SAND_HEAD = 0xAA0, TAB_SAND_COUNT = 0xAC0;      // between two of the same flower
constexpr int    MAX_CROSS_NODES = 64;
// constants the game's yield formula uses (read from the exe so the maths matches exactly)
constexpr uintptr_t RVA_F_WATER      = 0xABEBE4;   // 0.2 per watering
constexpr uintptr_t RVA_F_BOUNTY     = 0xD4F070;   // 0.5 with bounty fertilizer
constexpr uintptr_t RVA_F_RAND_SCALE = 0xAE9F4C;   // 0.4
constexpr uintptr_t RVA_F_RAND_UNIT  = 0xABEBE0;   // 1/32767
constexpr uintptr_t RVA_F_RAND_BASE  = 0xD4F088;   // 0.8

constexpr size_t OFF_PLOTS = 0x998, PLOT_SIZE = 24;
constexpr int    PLOTS = 15;
constexpr size_t FM_ACTIVE = 0x0, FM_STAGES = 0x18, FM_BUSY = 0x808;

#pragma pack(push, 1)
struct FarmEntry {
    uint8_t  index; uint8_t pad0[3];
    uint32_t seed, crop;
    uint8_t  type, a, b, c, d, e;
    uint8_t  pad1[2];
};
#pragma pack(pop)
static_assert(sizeof(FarmEntry) == 0x14, "farm entry layout");

using LookupFn    = bool(*)(void* table, int index, FarmEntry* out);
using HoursFn     = float(*)(uint64_t packed);
using NowFn       = bool(*)(uint64_t* packed);
using StageCalcFn = void(*)(void* fm);

StageCalcFn g_origStageCalc = nullptr;
using CrossFn = int(*)(void* fm, uint32_t field, uint32_t plot, int planted);
CrossFn g_origCross = nullptr;
std::atomic<bool> g_crossHooked{false};
std::atomic<bool> g_hooked{false};

uint8_t* PlotPtr(int i) { return reinterpret_cast<uint8_t*>(exeBase + RVA_SAVE + OFF_PLOTS + i * PLOT_SIZE); }
uint8_t* FarmMan() { return reinterpret_cast<uint8_t*>(exeBase + RVA_FARM_MAN); }
float    ExeFloat(uintptr_t rva) { float f; memcpy(&f, reinterpret_cast<void*>(exeBase + rva), 4); return f; }

struct PlotInfo {
    bool      planted = false;
    FarmEntry entry{};
    float     end[5] = {};      // end[s] = hour the plant leaves stage s (s = 1..4)
    float     hours = 0;
    int       stage = 0;
    uint64_t  planted_at = 0;
    uint32_t  fert = 0;
    uint8_t   yield = 0;
};

bool IsFlower(const FarmEntry& e) { return e.type == 3; }

// Same float maths and order as the game's stage calc (exe+0x3A2031..0x3A20D3).
void ComputeWindows(const FarmEntry& e, uint32_t fert, float end[5]) {
    float s = (fert == 1) ? 2.0f : 1.0f;
    float k = (fert == 2) ? 2.0f : 1.0f;
    float a = static_cast<float>(e.a) / s;
    float ab = static_cast<float>(e.b) / s + a;
    float abc = static_cast<float>(e.c) * k + ab;
    float abcd = static_cast<float>(e.d) * k + abc;
    end[0] = 0; end[1] = a; end[2] = ab; end[3] = abc; end[4] = abcd;
}

int StageAt(float h, const float end[5]) {
    if (end[1] > h) return 1;
    if (end[2] > h) return 2;
    if (end[3] > h) return 3;
    return end[4] <= h ? 5 : 4;
}

float HoursSince(uint64_t packed) { return reinterpret_cast<HoursFn>(exeBase + RVA_HOURS_SINCE)(packed); }

bool ReadPlot(int i, PlotInfo& out) {
    out = PlotInfo{};
    const uint8_t* p = PlotPtr(i);
    int8_t idx = static_cast<int8_t>(p[0]);
    if (idx < 0) return false;
    alignas(16) uint8_t buf[0x20] = {};
    if (!reinterpret_cast<LookupFn>(exeBase + RVA_FARM_LOOKUP)(reinterpret_cast<void*>(exeBase + RVA_FARM_TABLE), idx,
                                                              reinterpret_cast<FarmEntry*>(buf)))
        return false;
    memcpy(&out.entry, buf, sizeof(FarmEntry));
    memcpy(&out.fert, p + 0x04, 4);
    memcpy(&out.planted_at, p + 0x10, 8);
    out.yield = p[1];
    ComputeWindows(out.entry, out.fert, out.end);
    out.hours = HoursSince(out.planted_at);
    out.stage = StageAt(out.hours, out.end);
    out.planted = true;
    return true;
}

// ---- time arithmetic on the game's packed calendar time --------------------------------------
bool PackedToFt(uint64_t p, ULONGLONG& ft) {
    SYSTEMTIME st{};
    st.wYear = static_cast<WORD>(p & 0xFFFF);
    st.wMonth = static_cast<WORD>((p >> 16) & 0xFF);
    st.wDay = static_cast<WORD>((p >> 24) & 0xFF);
    st.wHour = static_cast<WORD>((p >> 32) & 0xFF);
    st.wMinute = static_cast<WORD>((p >> 40) & 0xFF);
    st.wSecond = static_cast<WORD>((p >> 48) & 0xFF);
    FILETIME f;
    if (!SystemTimeToFileTime(&st, &f)) return false;
    ft = (static_cast<ULONGLONG>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
    return true;
}

bool FtToPacked(ULONGLONG ft, uint64_t& p) {
    FILETIME f{static_cast<DWORD>(ft & 0xFFFFFFFF), static_cast<DWORD>(ft >> 32)};
    SYSTEMTIME st;
    if (!FileTimeToSystemTime(&f, &st)) return false;
    p = static_cast<uint64_t>(st.wYear) | (static_cast<uint64_t>(st.wMonth) << 16) |
        (static_cast<uint64_t>(st.wDay) << 24) | (static_cast<uint64_t>(st.wHour) << 32) |
        (static_cast<uint64_t>(st.wMinute) << 40) | (static_cast<uint64_t>(st.wSecond) << 48);
    return true;
}

constexpr ULONGLONG FT_PER_MINUTE = 600000000ULL;

// "now minus N minutes" in the game's format. The game ignores seconds, so whole minutes are exact.
bool PlantedTimeFor(int minutesAgo, uint64_t& out) {
    uint64_t now = 0;
    if (!reinterpret_cast<NowFn>(exeBase + RVA_GAME_NOW)(&now)) return false;
    ULONGLONG ft;
    if (!PackedToFt(now, ft)) return false;
    return FtToPacked(ft - static_cast<ULONGLONG>(minutesAgo) * FT_PER_MINUTE, out);
}

const char* StageName(int stage, bool flower) {
    switch (stage) {
        case 1: return "Sprout";
        case 2: return "Growing";
        case 3: return flower ? "In bloom" : "Almost ripe";
        case 4: return flower ? "Gone to seed" : "Ripe";
        case 5: return "Withered";
        default: return "?";
    }
}

// Moves plot i to `target` (1..4) by changing only its planted time. `late` puts it 1 hour before the end
// of the stage (never wither), otherwise 15 minutes into it (so ripe plants have the whole ripe time).
// Verified with the game's own hour calculation; restored if the result isn't the target stage.
// Game thread only.
bool SetStage(int i, int target, const char* why, bool late = false) {
    PlotInfo pi;
    if (target < 1 || target > 4 || !ReadPlot(i, pi)) return false;
    if (pi.stage == target && !late) return true;
    float start = pi.end[target - 1];
    float window = pi.end[target] - start;
    float into = late ? (window > 2.0f ? window - 1.0f : window * 0.5f)
                      : (window * 0.5f < 0.25f ? window * 0.5f : 0.25f);
    int minutes = static_cast<int>(std::ceil((start + into) * 60.0f));
    uint64_t newTime;
    if (!PlantedTimeFor(minutes, newTime)) { Log(LT_LOG_ERROR, "Garden: could not read the game clock"); return false; }

    uint8_t* p = PlotPtr(i);
    uint64_t oldTime;
    memcpy(&oldTime, p + 0x10, 8);
    memcpy(p + 0x10, &newTime, 8);
    float h = HoursSince(newTime);
    int got = StageAt(h, pi.end);
    if (got != target) {                                      // never leave a plot in an unexpected state
        memcpy(p + 0x10, &oldTime, 8);
        Log(LT_LOG_ERROR, "Garden: plot %d-%d check failed (wanted stage %d, got %d at %.2f h) - undone",
            i / 5 + 1, i % 5 + 1, target, got, h);
        return false;
    }
    if (target < 4) p[1] = 0;                                 // the game sets the yield again when it ripens
    bool flower = IsFlower(pi.entry);
    Log(LT_LOG_INFO, "Garden: %s (plot %d-%d) %s -> %s (%.1f h, withers at %.1f h; %s)",
        GameItemName(static_cast<int>(pi.entry.crop)).c_str(), i / 5 + 1, i % 5 + 1,
        StageName(pi.stage, flower), StageName(target, flower), h, pi.end[4], why);
    return true;
}

int MaxYield(const FarmEntry& e) {
    float base = static_cast<float>(e.e);
    float v = base * ExeFloat(RVA_F_WATER);
    v *= 8.0f;                                    // all 8 watering bits
    v += base;
    v += base * ExeFloat(RVA_F_BOUNTY);           // bounty fertilizer
    float roll = 32767.0f * ExeFloat(RVA_F_RAND_SCALE);
    roll *= ExeFloat(RVA_F_RAND_UNIT);
    roll += ExeFloat(RVA_F_RAND_BASE);            // best random roll
    int y = static_cast<int>(roll * v);
    if (y < 1) y = 1;
    if (y > 99) y = 99;
    return y;
}

// ---- hook: the game's stage update ------------------------------------------------------------
void Hook_StageCalc(void* fm) {
    if (cfg.gardenNeverWither) {
        for (int i = 0; i < PLOTS; ++i) {
            PlotInfo pi;
            if (!ReadPlot(i, pi)) continue;
            if (pi.stage == 5 || (pi.stage == 4 && pi.hours > pi.end[4] - 0.5f)) SetStage(i, 4, "never wither", true);
        }
    }
    g_origStageCalc(fm);
    if (cfg.gardenMaxYield) {
        const int32_t* stages = reinterpret_cast<const int32_t*>(static_cast<uint8_t*>(fm) + FM_STAGES);
        for (int i = 0; i < PLOTS; ++i) {
            PlotInfo pi;
            if (stages[i] != 4 || !ReadPlot(i, pi)) continue;
            int y = MaxYield(pi.entry);
            if (pi.yield < y) {
                PlotPtr(i)[1] = static_cast<uint8_t>(y);
                Log(LT_LOG_INFO, "Garden: %s (plot %d-%d) yield %d -> %d",
                    GameItemName(static_cast<int>(pi.entry.crop)).c_str(), i / 5 + 1, i % 5 + 1, pi.yield, y);
            }
        }
    }
}


// ---- hook: crossbreeding at planting ----------------------------------------------------------
struct CrossNode { uint8_t planted, neighbour, result, chance; uint32_t pad; CrossNode* next; };

// Visits the nodes of one crossbreed list (bounded by the game's own count and a hard limit).
template <typename F> void ForEachCross(size_t headOff, size_t countOff, F&& f) {
    uint8_t* table = reinterpret_cast<uint8_t*>(exeBase + RVA_FARM_TABLE);
    uint32_t count;
    memcpy(&count, table + countOff, 4);
    CrossNode* n;
    memcpy(&n, table + headOff, sizeof(n));
    for (uint32_t i = 0; i < count && i < MAX_CROSS_NODES && n; ++i, n = n->next) f(*n);
}

int Boosted(int chance, int mult) { int c = chance * mult; return c > 100 ? 100 : c; }

std::string FlowerName(int farmIndex) {
    alignas(16) uint8_t buf[0x20] = {};
    if (!reinterpret_cast<LookupFn>(exeBase + RVA_FARM_LOOKUP)(reinterpret_cast<void*>(exeBase + RVA_FARM_TABLE),
                                                              farmIndex, reinterpret_cast<FarmEntry*>(buf)))
        return "?";
    return GameItemName(static_cast<int>(reinterpret_cast<FarmEntry*>(buf)->crop));
}

// The chances are raised only for the duration of this one call and then put back, so nothing stays
// changed. The game's own crossbreed logic decides everything else.
int Hook_Crossbreed(void* fm, uint32_t field, uint32_t plot, int planted) {
    int mult = cfg.gardenCrossMult;
    if (mult <= 1) {
        int r = g_origCross(fm, field, plot, planted);
        if (r != planted && r >= 0)
            Log(LT_LOG_INFO, "Garden: crossbred! %s -> %s (plot %u-%u)", FlowerName(planted).c_str(),
                FlowerName(r).c_str(), (field & 0xFF) + 1, (plot & 0xFF) + 1);
        return r;
    }
    uint8_t* saved[2 * MAX_CROSS_NODES];
    uint8_t  orig[2 * MAX_CROSS_NODES];
    int n = 0;
    auto boost = [&](CrossNode& node) {
        saved[n] = &node.chance;
        orig[n] = node.chance;
        node.chance = static_cast<uint8_t>(Boosted(node.chance, mult));
        ++n;
    };
    ForEachCross(TAB_PAIR_HEAD, TAB_PAIR_COUNT, boost);
    ForEachCross(TAB_SAND_HEAD, TAB_SAND_COUNT, boost);
    int r = g_origCross(fm, field, plot, planted);
    for (int i = 0; i < n; ++i) *saved[i] = orig[i];
    if (r != planted && r >= 0)
        Log(LT_LOG_INFO, "Garden: crossbred! %s -> %s (plot %u-%u, chance x%d)", FlowerName(planted).c_str(),
            FlowerName(r).c_str(), (field & 0xFF) + 1, (plot & 0xFF) + 1, mult);
    return r;
}

// ---- edits from the menu, applied on the game thread --------------------------------------------
enum OpKind { OP_GROW_ALL, OP_SEED_ALL, OP_SET, OP_REFRESH };
struct Op { OpKind kind; int plot; int stage; };

SRWLOCK         g_lock = SRWLOCK_INIT;
std::vector<Op> g_ops;
std::atomic<bool> g_pending{false};
ULONGLONG       g_queuedAt = 0;

void Enqueue(OpKind kind, int plot = -1, int stage = 0) {
    AcquireSRWLockExclusive(&g_lock);
    g_ops.push_back({kind, plot, stage});
    g_pending = true;
    g_queuedAt = 0;
    ReleaseSRWLockExclusive(&g_lock);
}

bool GardenLoaded() { return FarmMan()[FM_ACTIVE] != 0; }
bool GardenBusy() { return FarmMan()[FM_BUSY] != 0; }   // planting / harvesting in progress

void GardenTask(void*) {
    if (!GameInPlay() || (GardenLoaded() && GardenBusy())) return;   // keep the edits, try again later
    std::vector<Op> ops;
    AcquireSRWLockExclusive(&g_lock);
    ops.swap(g_ops);
    g_pending = false;
    ReleaseSRWLockExclusive(&g_lock);

    int changed = 0;
    bool refresh = false;
    for (const auto& op : ops) {
        switch (op.kind) {
        case OP_GROW_ALL:
            for (int i = 0; i < PLOTS; ++i) {
                PlotInfo pi;
                if (!ReadPlot(i, pi)) continue;
                int target = IsFlower(pi.entry) ? 3 : 4;
                bool behind = pi.stage < target || pi.stage == 5;
                if (behind && SetStage(i, target, "grow now")) ++changed;
            }
            break;
        case OP_SEED_ALL:
            for (int i = 0; i < PLOTS; ++i) {
                PlotInfo pi;
                if (!ReadPlot(i, pi) || !IsFlower(pi.entry) || pi.stage == 4) continue;
                if (SetStage(i, 4, "go to seed")) ++changed;
            }
            break;
        case OP_SET:
            if (SetStage(op.plot, op.stage, "set by hand")) ++changed;
            break;
        case OP_REFRESH:
            refresh = true;
            break;
        }
    }
    if ((changed || refresh) && GardenLoaded() && g_hooked)
        reinterpret_cast<StageCalcFn>(exeBase + RVA_STAGE_CALC)(FarmMan());   // the game's own update
}

} // namespace

bool InstallGardenHooks() {
    bool ok = InstallHook(exeBase + RVA_STAGE_CALC, (void*)&Hook_StageCalc, (void**)&g_origStageCalc, "GardenStages");
    g_hooked = ok;
    bool cross = InstallHook(exeBase + RVA_CROSSBREED, (void*)&Hook_Crossbreed, (void**)&g_origCross, "Crossbreed");
    g_crossHooked = cross;
    return ok && cross;
}

void PumpGarden() {
    if (!g_pending) return;
    ULONGLONG now = GetTickCount64();
    if (now - g_queuedAt < 500) return;
    g_queuedAt = now;
    api->QueuePhaseUpdateTask(handle, GardenTask, nullptr);
}

void DrawGarden() {
    if (!g_hooked) { ImGui::TextDisabled("Garden tools are off (hook failed - see the log)."); return; }
    if (!GameInPlay()) { ImGui::TextDisabled("Load your save first."); return; }

    bool nw = cfg.gardenNeverWither, my = cfg.gardenMaxYield;
    if (ImGui::Checkbox("Never wither", &nw)) { cfg.gardenNeverWither = nw; if (nw) Enqueue(OP_REFRESH); }
    ImGui::SameLine();
    ImGui::TextDisabled("(ripe crops and seeding flowers wait for you)");
    if (ImGui::Checkbox("Max yield", &my)) { cfg.gardenMaxYield = my; if (my) Enqueue(OP_REFRESH); }
    ImGui::SameLine();
    ImGui::TextDisabled("(as if watered daily + Bounty Fertilizer, best roll)");

    // crossbreeding
    if (g_crossHooked) {
        static const int kMults[] = {1, 2, 3, 5, 10, 100};
        static const char* kLabels[] = {"normal", "x2", "x3", "x5", "x10", "always"};
        int cur = cfg.gardenCrossMult, sel = 0;
        for (int i = 0; i < 6; ++i) if (kMults[i] <= cur) sel = i;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.0f);
        if (ImGui::Combo("Crossbreed chance", &sel, kLabels, 6)) cfg.gardenCrossMult = kMults[sel];
        ImGui::SameLine();
        ImGui::TextDisabled("(when you plant a flower next to another)");
        if (ImGui::TreeNode("Flower combinations")) {
            int mult = cfg.gardenCrossMult;
            ImGui::TextDisabled("Plant the first flower next to the second. Chance now (normal).");
            ForEachCross(TAB_PAIR_HEAD, TAB_PAIR_COUNT, [&](const CrossNode& c) {
                if (!c.chance || c.result == c.planted) return;           // filler entries
                ImGui::BulletText("%s + %s -> %s   %d%% (%d%%)", FlowerName(c.planted).c_str(),
                                  FlowerName(c.neighbour).c_str(), FlowerName(c.result).c_str(),
                                  Boosted(c.chance, mult), c.chance);
            });
            ImGui::TextDisabled("Planted between two of the same flower:");
            ForEachCross(TAB_SAND_HEAD, TAB_SAND_COUNT, [&](const CrossNode& c) {
                if (!c.chance || c.result == c.planted) return;           // filler entries
                ImGui::BulletText("%s between two %s -> %s   %d%% (%d%%)", FlowerName(c.planted).c_str(),
                                  FlowerName(c.neighbour).c_str(), FlowerName(c.result).c_str(),
                                  Boosted(c.chance, mult), c.chance);
            });
            ImGui::TextDisabled("With both neighbours forming different pairs, each counts half.");
            ImGui::TreePop();
        }
    }

    if (ImGui::Button("Grow everything now")) Enqueue(OP_GROW_ALL);
    ImGui::SameLine();
    if (ImGui::Button("Flowers: go to seed")) Enqueue(OP_SEED_ALL);
    ImGui::TextDisabled("Crops ripen; flowers bloom (harvest = 1 flower). \"Go to seed\" makes flowers\n"
                        "give seeds instead. Withered plants are brought back too.");

    int planted = 0;
    if (ImGui::BeginTable("plots", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
        ImGui::TableSetupColumn("plant", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("stage", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("set", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        for (int i = 0; i < PLOTS; ++i) {
            PlotInfo pi;
            if (!ReadPlot(i, pi)) continue;
            ++planted;
            bool flower = IsFlower(pi.entry);
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%d-%d %s", i / 5 + 1, i % 5 + 1, GameItemName(static_cast<int>(pi.entry.crop)).c_str());
            ImGui::TableNextColumn();
            if (pi.stage == 5) ImGui::TextColored(ImVec4(0.9f, 0.5f, 0.4f, 1), "Withered");
            else {
                float left = pi.end[pi.stage] - pi.hours;
                ImGui::Text("%s (%.0fh)", StageName(pi.stage, flower), left < 0 ? 0 : left);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(pi.stage == 4 ? "Hours until it withers" : "Hours until the next stage");
            }
            ImGui::TableNextColumn();
            static const char* kShort[2][4] = {{"Sprout", "Grow", "Almost", "Ripe"}, {"Sprout", "Grow", "Bloom", "Seeds"}};
            for (int s = 1; s <= 4; ++s) {
                if (s > 1) ImGui::SameLine();
                bool cur = pi.stage == s;
                if (cur) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
                if (ImGui::SmallButton(kShort[flower ? 1 : 0][s - 1]) && !cur) Enqueue(OP_SET, i, s);
                if (cur) ImGui::PopStyleColor();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!planted) ImGui::TextDisabled("Nothing planted. Plant seeds in your garden first.");
    if (g_pending) ImGui::TextDisabled("applying...");
    else ImGui::TextDisabled(GardenLoaded() ? "You're at the garden: changes show right away."
                                            : "Plants update the next time you visit the garden.");
}

} // namespace st
