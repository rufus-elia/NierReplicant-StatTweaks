// Inventory editor for the StatTweaks menu: items, gold and weapons.
//
// Every change goes through the game's own functions - the same ones its quest scripts use
// (_SetItemNum, _SetMoney, _SetWeaponLevel) - and runs on the game thread via Lunar Tear's
// QueuePhaseUpdateTask. Nothing is written while the game is loading or no player is loaded.
//
// Verified against the 2021-06-02 Steam exe and the game's own data (nier_item.itdll, text_common)
// and checked against real save files:
//   save data            exe+0x4374A20  item counts u8[768] at +0xC0, gold at +0xBC,
//                                       weapon levels s8[64] at +0x4AC (-1 = not owned, 0..3 = Lv1-4)
//   item records         exe+0x435B560  void*[768] by item ID -> {id, category, ?, nameTextId, ...}
//   item table (ITD)     exe+0x435B558  pointer, null until the game has loaded it
//   weapon records       exe+0x47C2670  void*[64] -> {..., +0x14 nameTextId}
//   GetItemCount         exe+0x3BBDA0   u8  (save, id)                   (handles the Kaine segment)
//   SetItemNum           exe+0x3B68C0   u8  (records, id, u8 count)      clamps to the stack cap,
//                                       marks the item as obtained, updates quests
//   SetMoney             exe+0x3BE090   void(save, int)                  clamps 0..9,999,999
//   SetWeaponLevel       exe+0x3BE340   void(save, index, level)         refuses to un-own the
//                                       equipped weapon, refreshes the weapon lists
//   GetEquippedWeapon    exe+0x3BBF60   int (save)
// Stack caps (exe+0x3B4B60): category & 0xF0 -> 1, category & 1 (recovery) -> 10, else 99.

#include "Common.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "imgui.h"

namespace st {
namespace {

constexpr uintptr_t RVA_SAVE              = 0x4374A20;
constexpr uintptr_t RVA_ITEM_RECORDS      = 0x435B560;
constexpr uintptr_t RVA_ITEM_TABLE        = 0x435B558;
constexpr uintptr_t RVA_WEAPON_RECORDS    = 0x47C2670;
constexpr uintptr_t RVA_GET_ITEM_COUNT    = 0x3BBDA0;
constexpr uintptr_t RVA_SET_ITEM_NUM      = 0x3B68C0;
constexpr uintptr_t RVA_SET_MONEY         = 0x3BE090;
constexpr uintptr_t RVA_SET_WEAPON_LEVEL  = 0x3BE340;
constexpr uintptr_t RVA_GET_EQUIPPED      = 0x3BBF60;
constexpr uintptr_t RVA_LOADING_FLAG      = 0x4B1C9B4;

constexpr size_t OFF_GOLD          = 0xBC;
constexpr size_t OFF_WEAPON_LEVELS = 0x4AC;
constexpr size_t OFF_KAINE_MODE    = 0xE30;   // 1 while playing as Kainé (her own inventory)

constexpr int ITEM_COUNT   = 0x300;
constexpr int WEAPON_COUNT = 64;
constexpr int MAX_GOLD     = 9999999;
// Weapon names live at text IDs 3000000 + 100*n. The last one, Kainé's Sword, is a normal weapon for Nier: the
// game hands it to him at her shack after Ending E (script Kaines_Sword_Get). "Kainé's Axe" has a name but no
// weapon record. The four NieR:Automata DLC weapons are named elsewhere (1507600-1507900); they are listed
// only when the save already has them, so the DLC stays what unlocks them.
constexpr int WEAPON_TEXT_FIRST = 3000000, WEAPON_TEXT_LAST = 3003300;
constexpr int DLC_WEAPON_TEXT_FIRST = 1507600, DLC_WEAPON_TEXT_LAST = 1507900;

using GetItemCountFn   = uint64_t(*)(void* save, unsigned id);
using SetItemNumFn     = uint8_t(*)(void* records, int id, uint8_t count);
using SetMoneyFn       = void(*)(void* save, int amount);
using SetWeaponLevelFn = void(*)(void* save, int index, int level);
using GetEquippedFn    = int(*)(void* save);

void* Save() { return reinterpret_cast<void*>(exeBase + RVA_SAVE); }
void* const* ItemRecords() { return reinterpret_cast<void* const*>(exeBase + RVA_ITEM_RECORDS); }
void* const* WeaponRecords() { return reinterpret_cast<void* const*>(exeBase + RVA_WEAPON_RECORDS); }
template <typename T> T Read(const void* p, size_t off) {
    T v; memcpy(&v, static_cast<const uint8_t*>(p) + off, sizeof(T)); return v;
}

// ---- catalogue (built once from the game's own tables, names in the game's language) -----------
enum Group { G_RECOVERY, G_CULTIVATION, G_FISHING, G_MATERIALS, G_KEY, G_DOCUMENTS, G_MAPS, G_COUNT };
const char* kGroupNames[G_COUNT] = {"Recovery", "Cultivation", "Fishing", "Materials",
                                    "Key items", "Documents", "Maps"};

struct Item { int id; int cap; Group group; std::string name; };
struct Weapon { int index; bool dlc; std::string name; };

std::vector<Item>   g_items;
std::vector<Weapon> g_weapons;
bool                g_catalogued = false;
int                 g_catalogueLang = 0;
SRWLOCK             g_catalogueLock = SRWLOCK_INIT;
ULONGLONG           g_lastCatalogTry = 0;

Group GroupOf(uint32_t category) {
    switch (category) {
        case 1:  return G_RECOVERY;
        case 2:  return G_CULTIVATION;
        case 4:  return G_FISHING;
        case 8:  return G_MATERIALS;
        case 16: return G_DOCUMENTS;
        case 64: return G_MAPS;
        default: return G_KEY;
    }
}

// The limit right now: recovery items are 99 while the bigger-stacks option is on.
int CapNow(const Item& it) { return it.cap == 10 && BigStacksOn() ? 99 : it.cap; }

int CapOf(uint32_t category) { return (category & 0xF0) ? 1 : ((category & 1) ? 10 : 99); }

// Game text is UTF-8 (text_common); fall back to Shift-JIS just in case.
std::string ToUtf8(const char* s) {
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0) > 0) return s;
    int n = MultiByteToWideChar(932, 0, s, -1, nullptr, 0);
    if (n <= 0) return s;
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(932, 0, s, -1, &w[0], n);
    int m = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(m > 0 ? m : 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &out[0], m, nullptr, nullptr);
    out.resize(strlen(out.c_str()));
    return out;
}

bool TextFor(int textId, std::string& out) {
    if (!api->game || !api->game->GetLocalizedString || !api->game->localeData) return false;
    const char* s = api->game->GetLocalizedString(api->game->localeData, textId);
    if (!s || !s[0] || (s[0] == '?' && !s[1]) || !strncmp(s, "<NoText", 7)) return false;   // unused entries
    out = ToUtf8(s);
    return true;
}

// Reads the game's tables into new lists and swaps them in. Render thread only.
bool BuildCatalogue() {
    if (!*reinterpret_cast<void* const*>(exeBase + RVA_ITEM_TABLE)) return false;   // not loaded yet
    std::vector<Item> items;
    std::vector<Weapon> weapons;

    void* const* recs = ItemRecords();
    for (int id = 0; id < ITEM_COUNT; ++id) {
        const void* r = recs[id];
        if (!r || Read<int32_t>(r, 0x0) != id) continue;
        uint32_t category = Read<uint32_t>(r, 0x4);
        Item it{id, CapOf(category), GroupOf(category), {}};
        if (!TextFor(Read<int32_t>(r, 0xC), it.name)) continue;   // unused / placeholder entries
        items.push_back(it);
    }

    void* const* wrecs = WeaponRecords();
    for (int i = 0; i < WEAPON_COUNT; ++i) {
        const void* r = wrecs[i];
        if (!r) continue;
        int textId = Read<int32_t>(r, 0x14);
        bool dlc = textId >= DLC_WEAPON_TEXT_FIRST && textId <= DLC_WEAPON_TEXT_LAST;
        if (!dlc && (textId < WEAPON_TEXT_FIRST || textId > WEAPON_TEXT_LAST)) continue;
        Weapon w{i, dlc, {}};
        if (!TextFor(textId, w.name)) continue;
        weapons.push_back(w);
    }
    if (items.size() < 100 || weapons.empty()) return false;   // tables not fully there yet

    AcquireSRWLockExclusive(&g_catalogueLock);                 // the game thread reads these while applying edits
    g_items.swap(items);
    g_weapons.swap(weapons);
    ReleaseSRWLockExclusive(&g_catalogueLock);
    g_catalogued = true;
    Log(LT_LOG_INFO, "Inventory: %d items, %d weapons found (game language %d)", (int)g_items.size(),
        (int)g_weapons.size(), GameLanguage());
    if (cfg.debug) {
        for (const auto& it : g_items)
            Log(LT_LOG_INFO, "  item %3d  cap %2d  %-11s %s", it.id, it.cap, kGroupNames[it.group], it.name.c_str());
        for (const auto& w : g_weapons) Log(LT_LOG_INFO, "  weapon %2d  %s", w.index, w.name.c_str());
    }
    return true;
}

// ---- state checks -------------------------------------------------------------------------------
bool InGame() {
    if (!api->game) return false;
    if (*reinterpret_cast<const uint8_t*>(exeBase + RVA_LOADING_FLAG)) return false;
    if (!*reinterpret_cast<void* const*>(exeBase + RVA_ITEM_TABLE)) return false;
    PlayableManager* pm = api->game->GetPlayableManager ? api->game->GetPlayableManager() : nullptr;
    return pm && api->game->GetActorPlayable(pm);
}

bool KaineMode() { return Read<int32_t>(Save(), OFF_KAINE_MODE) == 1; }

int ItemCount(int id) {
    return static_cast<int>(reinterpret_cast<GetItemCountFn>(exeBase + RVA_GET_ITEM_COUNT)(Save(), id) & 0xFF);
}
int Gold() { return Read<int32_t>(Save(), OFF_GOLD); }
int WeaponLevel(int index) { return Read<int8_t>(Save(), OFF_WEAPON_LEVELS + index); }
int EquippedWeapon() { return reinterpret_cast<GetEquippedFn>(exeBase + RVA_GET_EQUIPPED)(Save()); }

const char* WeaponName(int index) {
    for (const auto& w : g_weapons) if (w.index == index) return w.name.c_str();
    return "?";
}
const Item* FindItem(int id) {
    for (const auto& it : g_items) if (it.id == id) return &it;
    return nullptr;
}
// Can this weapon be added or levelled? DLC weapons only if the save already has them.
bool Editable(const Weapon& w) { return !w.dlc || WeaponLevel(w.index) >= 0; }
bool IsEditableWeapon(int index) {
    for (const auto& w : g_weapons) if (w.index == index) return Editable(w);
    return false;
}

// ---- edits: queued from the menu, applied on the game thread ------------------------------------
enum OpKind { OP_ITEM, OP_GOLD, OP_WEAPON };
struct Op { OpKind kind; int id; int value; };

SRWLOCK            g_lock = SRWLOCK_INIT;
std::vector<Op>    g_ops;
std::atomic<bool>  g_pending{false};
ULONGLONG          g_queuedAt = 0;
std::atomic<int>   g_applied{0};

void Enqueue(OpKind kind, int id, int value) {
    AcquireSRWLockExclusive(&g_lock);
    for (auto& op : g_ops) {                       // a newer value for the same thing replaces it
        if (op.kind == kind && op.id == id) { op.value = value; ReleaseSRWLockExclusive(&g_lock); return; }
    }
    g_ops.push_back({kind, id, value});
    g_pending = true;
    g_queuedAt = 0;                                // queue the game-thread task right away
    ReleaseSRWLockExclusive(&g_lock);
}

void ApplyOp(const Op& op) {
    void* save = Save();
    switch (op.kind) {
    case OP_ITEM: {
        const Item* it = FindItem(op.id);
        if (!it || KaineMode()) return;
        int before = ItemCount(op.id);
        int cap = CapNow(*it);
        int want = op.value < 0 ? 0 : (op.value > cap ? cap : op.value);
        if (want == before) return;
        reinterpret_cast<SetItemNumFn>(exeBase + RVA_SET_ITEM_NUM)(
            reinterpret_cast<void*>(exeBase + RVA_ITEM_RECORDS), op.id, static_cast<uint8_t>(want));
        Log(LT_LOG_INFO, "Inventory: %s %d -> %d", it->name.c_str(), before, ItemCount(op.id));
        break;
    }
    case OP_GOLD: {
        int before = Gold();
        int want = op.value < 0 ? 0 : (op.value > MAX_GOLD ? MAX_GOLD : op.value);
        if (want == before) return;
        reinterpret_cast<SetMoneyFn>(exeBase + RVA_SET_MONEY)(save, want);
        Log(LT_LOG_INFO, "Inventory: gold %d -> %d", before, Gold());
        break;
    }
    case OP_WEAPON: {
        if (KaineMode() || !IsEditableWeapon(op.id)) return;
        int before = WeaponLevel(op.id);
        int want = op.value < 0 ? 0 : (op.value > 3 ? 3 : op.value);   // never removes a weapon
        if (want == before) return;
        reinterpret_cast<SetWeaponLevelFn>(exeBase + RVA_SET_WEAPON_LEVEL)(save, op.id, want);
        int after = WeaponLevel(op.id);
        Log(LT_LOG_INFO, "Inventory: %s %s -> Lv%d", WeaponName(op.id),
            before < 0 ? "not owned" : (std::string("Lv") + std::to_string(before + 1)).c_str(), after + 1);
        break;
    }
    }
    ++g_applied;
}

void InventoryTask(void*) {
    if (!InGame()) return;                         // keep the edits; the pump tries again
    std::vector<Op> ops;
    AcquireSRWLockExclusive(&g_lock);
    ops.swap(g_ops);
    g_pending = false;
    ReleaseSRWLockExclusive(&g_lock);
    AcquireSRWLockShared(&g_catalogueLock);
    for (const auto& op : ops) ApplyOp(op);
    ReleaseSRWLockShared(&g_catalogueLock);
}

// ---- menu helpers -------------------------------------------------------------------------------
ImGuiTextFilter g_filter;
bool g_showStory = false;
int  g_goldEdit = -1;
int  g_goldSeen = -1;

bool Matches(const char* name) { return g_filter.PassFilter(name); }

void ItemTable(Group group) {
    bool story = group == G_KEY || group == G_DOCUMENTS || group == G_MAPS;
    if (story && !g_showStory) {
        ImGui::TextWrapped("Story items. Getting these early can skip or break quests and events. "
                           "Viewing them is safe; changing them is at your own risk.");
        if (ImGui::Button("Show story items")) g_showStory = true;
        return;
    }
    if (!story) {
        int cap = group == G_RECOVERY && !BigStacksOn() ? 10 : 99;
        char label[64];
        snprintf(label, sizeof(label), "Max all %s (%d)", kGroupNames[group], cap);
        if (ImGui::Button(label))
            for (const auto& it : g_items) if (it.group == group) Enqueue(OP_ITEM, it.id, CapNow(it));
        if (group == G_RECOVERY && BigStacksAvailable()) {
            bool big = cfg.bigRecoveryStacks;
            if (ImGui::Checkbox("Recovery items stack to 99 (normally 10)", &big)) { cfg.bigRecoveryStacks = big; ApplyStacks(); }
            ImGui::TextDisabled("Applies everywhere: pickups, shops and this editor. If you turn it off or\n"
                                "remove the mod, the game trims stacks back to 10.");
        }
    }

    float h = ImGui::GetTextLineHeightWithSpacing() * 14.0f;
    if (!ImGui::BeginTable("items", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH,
                           ImVec2(0, h)))
        return;
    ImGui::TableSetupScrollFreeze(0, 0);
    ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 1.6f);
    ImGui::TableSetupColumn("count", ImGuiTableColumnFlags_WidthStretch, 1.2f);
    ImGui::TableSetupColumn("btn", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 5.5f);
    for (const auto& it : g_items) {
        if (it.group != group || !Matches(it.name.c_str())) continue;
        ImGui::PushID(it.id);
        ImGui::TableNextRow();
        int count = ItemCount(it.id);
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        if (count) ImGui::TextUnformatted(it.name.c_str()); else ImGui::TextDisabled("%s", it.name.c_str());
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
        int v = count;
        if (ImGui::InputInt("##n", &v, 1, 10)) Enqueue(OP_ITEM, it.id, v < 0 ? 0 : (v > CapNow(it) ? CapNow(it) : v));
        ImGui::TableNextColumn();
        if (ImGui::SmallButton("Max")) Enqueue(OP_ITEM, it.id, CapNow(it));
        ImGui::SameLine();
        if (ImGui::SmallButton("0")) Enqueue(OP_ITEM, it.id, 0);
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void WeaponTable() {
    if (KaineMode()) { ImGui::TextDisabled("Weapons can't be changed while playing as Kainé."); return; }
    int owned = 0, total = 0;
    for (const auto& w : g_weapons) {
        if (!Editable(w)) continue;
        ++total;
        if (WeaponLevel(w.index) >= 0) ++owned;
    }
    ImGui::Text("Owned: %d / %d", owned, total);
    ImGui::SameLine();
    if (ImGui::Button("Get all (Lv1)"))
        for (const auto& w : g_weapons) if (Editable(w) && WeaponLevel(w.index) < 0) Enqueue(OP_WEAPON, w.index, 0);
    ImGui::SameLine();
    if (ImGui::Button("Max all owned (Lv4)"))
        for (const auto& w : g_weapons) if (WeaponLevel(w.index) >= 0) Enqueue(OP_WEAPON, w.index, 3);
    ImGui::TextDisabled("Weapons can be added or levelled, not removed. If you change the one you're\n"
                        "holding, re-equip it to refresh. A weapon the story hands you later may\n"
                        "come back at Lv1.");

    float h = ImGui::GetTextLineHeightWithSpacing() * 14.0f;
    if (!ImGui::BeginTable("weapons", 2, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH,
                           ImVec2(0, h)))
        return;
    ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 1.3f);
    ImGui::TableSetupColumn("lv", ImGuiTableColumnFlags_WidthStretch, 1.7f);
    int equipped = EquippedWeapon();
    for (const auto& w : g_weapons) {
        if (!Editable(w) || !Matches(w.name.c_str())) continue;
        ImGui::PushID(w.index);
        ImGui::TableNextRow();
        int lv = WeaponLevel(w.index);
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        if (lv < 0) ImGui::TextDisabled("%s", w.name.c_str());
        else ImGui::Text("%s%s", w.name.c_str(), w.index == equipped ? "  (equipped)" : "");
        ImGui::TableNextColumn();
        for (int l = 0; l < 4; ++l) {
            char b[8];
            snprintf(b, sizeof(b), "Lv%d", l + 1);
            if (l) ImGui::SameLine();
            bool cur = lv == l;
            if (cur) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            if (ImGui::SmallButton(b) && !cur) Enqueue(OP_WEAPON, w.index, l);
            if (cur) ImGui::PopStyleColor();
        }
        if (lv < 0) { ImGui::SameLine(); ImGui::TextDisabled("not owned"); }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

} // namespace

bool GameInPlay() { return InGame(); }

bool RefreshCatalogue() {
    int lang = GameLanguage();
    if (g_catalogued && lang == g_catalogueLang) return false;
    ULONGLONG now = GetTickCount64();
    if (now - g_lastCatalogTry < 1000) return false;
    g_lastCatalogTry = now;
    if (!InGame() || !BuildCatalogue()) return false;
    g_catalogueLang = lang;
    return true;
}

std::string CatalogueText() {
    std::string all;
    for (const auto& it : g_items) all += it.name;
    for (const auto& w : g_weapons) all += w.name;
    return all;
}

std::string GameItemName(int id) {
    std::string name;
    if (id >= 0 && id < ITEM_COUNT && *reinterpret_cast<void* const*>(exeBase + RVA_ITEM_TABLE)) {
        const void* r = ItemRecords()[id];
        if (r && Read<int32_t>(r, 0x0) == id && TextFor(Read<int32_t>(r, 0xC), name)) return name;
    }
    return "Item " + std::to_string(id);
}

// Called every frame from the overlay (render thread).
void PumpInventory() {
    if (!g_pending) return;
    ULONGLONG now = GetTickCount64();
    if (now - g_queuedAt < 500) return;            // Lunar Tear drops tasks while the game is paused
    g_queuedAt = now;
    api->QueuePhaseUpdateTask(handle, InventoryTask, nullptr);
}

void DrawInventory() {
    if (!InGame()) {
        ImGui::TextDisabled("Load your save first - the editor works once you're in the game.");
        return;
    }
    if (!g_catalogued) { ImGui::TextDisabled("Waiting for the game's item tables..."); return; }
    if (KaineMode()) { ImGui::TextDisabled("The editor is off while you're playing as Kainé."); return; }

    // gold
    int gold = Gold();
    if (gold != g_goldSeen) { g_goldSeen = gold; g_goldEdit = gold; }   // follow the game's value
    ImGui::AlignTextToFramePadding();
    ImGui::Text("Gold: %d", gold);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
    ImGui::InputInt("##gold", &g_goldEdit, 1000, 10000);
    if (g_goldEdit < 0) g_goldEdit = 0;
    if (g_goldEdit > MAX_GOLD) g_goldEdit = MAX_GOLD;
    ImGui::SameLine();
    if (ImGui::Button("Set gold")) Enqueue(OP_GOLD, 0, g_goldEdit);

    ImGui::SetNextItemWidth(-FLT_MIN);
    g_filter.Draw("##search");
    if (!g_filter.IsActive()) {
        ImVec2 p = ImGui::GetItemRectMin();
        ImGui::GetWindowDrawList()->AddText(ImVec2(p.x + ImGui::GetStyle().FramePadding.x, p.y + ImGui::GetStyle().FramePadding.y),
                                            ImGui::GetColorU32(ImGuiCol_TextDisabled), "Search...");
    }

    if (ImGui::BeginTabBar("invtabs", ImGuiTabBarFlags_FittingPolicyScroll)) {
        for (int g = 0; g < G_COUNT; ++g) {
            if (ImGui::BeginTabItem(kGroupNames[g])) { ItemTable(static_cast<Group>(g)); ImGui::EndTabItem(); }
            if (g == G_MATERIALS && ImGui::BeginTabItem("Weapons")) { WeaponTable(); ImGui::EndTabItem(); }
        }
        ImGui::EndTabBar();
    }
    if (g_pending) ImGui::TextDisabled("applying... (needs the game unpaused)");
    else ImGui::TextDisabled("Changes are saved the next time you save the game.");
}

} // namespace st
