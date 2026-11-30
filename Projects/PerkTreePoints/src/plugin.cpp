// PerkTreePoints -- per-tree perk points for the zz_levelcap modpack (KCD2 1.5.6 Steam, WHGame 0x6A350E20).
//
// Replaces PerkDiagnostic.dll ("Perk Progression Controller", one global 42-point schedule for every tree).
// Here every tree owns exactly as many points as it has attainable perks, paid out gradually up to level 80 and
// always behind the unlocks -- points never pile up, and there is a real choice until the tree is complete.
//
//   available(tree) = max(0, target(tree, level) - spent(tree))
//   target(tree, L) = number of entries <= L in that tree's point list below (generated offline from the
//                     installed perk tables; total = attainable perks, reached at level 80)
//   spent(tree)     = the player's own perks of that tree (definition visibility == 2), counted live
//
// Memory layout (WHGame 1.5.6, cross-checked against PerkDiagnostic.dll v29 and libKCD2 headers):
//   soul = [clientActor + 0x668]
//   perk list = soul+0x758 (C_PerkList); perks = [soul+0x798 .. soul+0x7A0) (C_Perk*)
//   C_Perk: +0x08 definition (S_Perk*), +0x10 16-byte id
//   S_Perk: +0x48 stat selector (<=3 stat tree), +0x4C skill selector, +0x54 visibility (2 = tree perk);
//           main tree = stat 10 / skill 35
//   points = uint16 array [soul+0x7B0]: +0x10+2k stats, +0x24+2i skills, +0x6A main
//   levels: stat k int soul+0x56C+8k, skill i int soul+0x5E8+8i, main floor(derived stat 0x1C)
//   remove perk = 0xA2043C(C_PerkList*, const GUID*)  (what the Lua soul:RemovePerk bind calls)
//
// Mode (PerkTreePoints.ini next to the DLL, or console ptp_mode):
//   0 off, 1 PREVIEW (default: read and log only, never writes), 2 ACTIVE (writes the point counts)
// Console: ptp_dump 1  -- log every tree now
//          ptp_reset 1 -- remove all bought tree perks (mode 2); in mode 1 it only logs what it would remove
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "KCSE/KCSEAPI.h"
#include "crysystem/CCryAction.h"
#include "crysystem/SSystemGlobalEnvironment.h"
#include "REL.h"
#include "Offsets/vtables/ITimer.h"

namespace {

#define PTP_LOG(fmt, ...) do { \
    if (auto* _env = SSystemGlobalEnvironment::GetInstance(); _env && _env->pLog) \
        _env->pLog->LogAlways("[PTP] " fmt, ##__VA_ARGS__); \
} while (0)

constexpr std::uint32_t kGameStamp = 0x6A350E20;
constexpr std::size_t   kRemovePerk = 0xA2043C;
constexpr std::uint32_t kSkipSkillMask = 0x2240220;   // skill ids without a player tree (PerkDiagnostic)

enum class Kind { Stat, Skill, Main };
struct Tree { Kind kind; int idx; const char* name; int lv[48]; };

// Generated from the installed tables (zz_levelcap relayout + perk mods, effective exclusivity table, minus the
// perks hidden by zz_perkprune, plus zz_capstone).  One entry per attainable perk = the level at which that point
// is granted.  Schedule: the N ordinary perks spread evenly over levels 1..80 (point i at ceil(80*i/N)), never
// more than the perks unlocked at that level; the fishing tree (bohemianangler, perks up to 30) over 1..30.
// v1.6: 47 tier-3 perks (weaker early versions of later perks) restored - only true tier-1/2 duplicates stay hidden.
// v1.5 (perk audit 2026-11-30): Butcher and three orphaned mastery copies hidden, Wildrider / Golden Tongue moved.
// zz_capstone late perks (one per trade-off pair, gated on owning one side) add their point at their own level, 95.
const Tree kTrees[] = {
    {Kind::Skill, 0, "stealth", {4,7,10,13,16,20,23,26,29,32,36,39,42,45,48,52,55,58,61,64,68,71,74,77,80}},
    {Kind::Skill, 1, "horse", {3,5,8,10,12,15,17,19,22,24,26,29,31,33,36,38,40,43,45,48,50,52,55,57,59,62,64,66,69,71,73,76,78,80}},
    {Kind::Skill, 2, "warfare", {3,6,9,12,15,18,20,23,26,29,32,35,38,40,43,46,49,52,55,58,60,63,66,69,72,75,78,80,95}},
    {Kind::Skill, 4, "thievery", {3,6,9,12,15,18,21,24,27,30,33,36,39,42,45,48,51,54,57,60,63,66,69,72,75,78,80}},
    {Kind::Skill, 6, "alchemy", {3,5,8,10,13,15,17,20,22,25,27,30,32,34,37,39,42,44,47,49,51,54,56,59,61,64,66,68,71,73,76,78,80}},
    {Kind::Skill, 8, "craftsmanship", {4,7,10,13,16,20,23,26,29,32,36,39,42,45,48,52,55,58,61,64,68,71,74,77,80}},
    {Kind::Skill, 10, "fishing", {6,7,8,10,11,12,14,15,16,18,19,20,22,23,24,26,27,29,30}},
    {Kind::Skill, 13, "drinking", {3,6,9,12,15,18,21,24,27,30,33,36,39,42,45,48,51,54,57,60,63,66,69,72,75,78,80}},
    {Kind::Skill, 14, "survival", {4,7,10,13,16,20,23,26,29,32,36,39,42,45,48,52,55,58,61,64,68,71,74,77,80}},
    {Kind::Skill, 16, "sword", {4,7,10,14,17,20,24,27,30,34,37,40,44,47,50,54,57,60,64,67,70,74,77,80}},
    {Kind::Skill, 17, "mace", {4,7,10,14,17,20,24,27,30,34,37,40,44,47,50,54,57,60,64,67,70,74,77,80}},
    {Kind::Skill, 19, "marksmanship", {4,7,10,14,17,20,24,27,30,34,37,40,44,47,50,54,57,60,64,67,70,74,77,80}},
    {Kind::Skill, 23, "polearm", {4,7,11,14,18,21,25,28,32,35,39,42,46,49,53,56,60,63,67,70,74,77,80}},
    {Kind::Skill, 24, "unarmed", {4,7,10,13,16,20,23,26,29,32,36,39,42,45,48,52,55,58,61,64,68,71,74,77,80}},
    {Kind::Skill, 26, "scholarship", {4,7,10,13,16,19,22,25,28,31,34,37,40,44,47,50,53,56,59,62,65,68,71,74,77,80}},
    {Kind::Skill, 34, "houndmaster", {4,7,10,14,17,20,24,27,30,34,37,40,44,47,50,54,57,60,64,67,70,74,77,80}},
    {Kind::Main, 0, "main", {2,4,6,8,10,12,14,16,18,20,22,24,26,28,30,32,34,36,38,40,41,43,45,47,49,51,53,55,57,62,65,67,69,70,70,72,74,75,77,79,80,95,95}},
    {Kind::Stat, 0, "strength", {4,7,10,13,16,19,22,25,28,31,34,37,40,44,47,50,53,56,59,62,65,68,71,74,77,80}},
    {Kind::Stat, 1, "agility", {4,7,10,13,16,19,22,25,28,31,34,37,40,44,47,50,53,56,59,62,65,68,71,74,77,80}},
    {Kind::Stat, 2, "vitality", {3,6,9,12,14,17,20,23,25,28,31,34,36,39,42,45,47,50,53,56,58,61,64,67,69,72,75,78,80}},
    {Kind::Stat, 3, "speech", {4,7,10,13,16,20,23,26,29,32,36,39,42,45,48,52,55,58,61,64,68,71,74,77,80}},
};
constexpr int kNumTrees = static_cast<int>(sizeof(kTrees) / sizeof(kTrees[0]));

int Target(const Tree& t, int level)
{
    int n = 0;
    for (int v : t.lv) { if (v <= 0) break; if (v <= level) ++n; }
    return n;
}
int Total(const Tree& t)
{
    int n = 0;
    for (int v : t.lv) { if (v <= 0) break; ++n; }
    return n;
}
std::size_t SlotOff(const Tree& t)
{
    switch (t.kind) {
        case Kind::Stat:  return 0x10 + 2 * static_cast<std::size_t>(t.idx);
        case Kind::Skill: return 0x24 + 2 * static_cast<std::size_t>(t.idx);
        default:          return 0x6A;
    }
}

// ---- settings --------------------------------------------------------------------------------
int g_mode = 1;            // 0 off, 1 preview, 2 active
bool g_ready = false;

// ---- per-tick snapshot -------------------------------------------------------------------------
struct TreeState { int level, spent, slot, desired; };
TreeState g_last[kNumTrees];
bool      g_haveLast = false;
int       g_unclassified = 0;
int       g_unresolved = 0;
int       g_dumpPending = 0;        // dump all trees on the next good tick(s)
double    g_nextTick = 0.0;
double    g_loadAt = -1.0;

template <class T> T At(const void* p, std::size_t off) { return *reinterpret_cast<const T*>(static_cast<const char*>(p) + off); }
template <class T> T* Ptr(void* p, std::size_t off) { return reinterpret_cast<T*>(static_cast<char*>(p) + off); }

using DerivedFn = float(__fastcall*)(const void* soul, int stat, std::int64_t);
using RemoveFn  = bool(__fastcall*)(void* perkList, const void* guid);
DerivedFn f_derived = nullptr;
RemoveFn  f_remove = nullptr;

double Now()   // wall clock (the game's UI timer did not advance for this task in v1)
{
    LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}
int g_lastGate = -1;
void Gate(int g, const char* why)
{
    if (g_dumpPending > 0 && g != g_lastGate) PTP_LOG("waiting: %s", why);
    g_lastGate = g;
}

void* GetSoul()
{
    auto* fw = CCryAction::GetInstance();
    if (!fw) return nullptr;
    void* actor = fw->GetClientActor();
    if (!actor) return nullptr;
    return At<void*>(actor, 0x668);
}

// tree index for a perk definition, -1 = not a tree perk, -2 = tree perk of a tree we do not manage
int TreeOf(const void* def)
{
    const std::uint32_t vis = At<std::uint32_t>(def, 0x54);
    if (vis != 2) return -1;
    const std::uint32_t stat = At<std::uint32_t>(def, 0x48);
    const std::uint32_t skill = At<std::uint32_t>(def, 0x4C);
    Kind k; int idx;
    if (stat <= 3) { k = Kind::Stat; idx = static_cast<int>(stat); }
    else if (skill <= 0x22 && !(skill <= 25 && ((kSkipSkillMask >> skill) & 1))) { k = Kind::Skill; idx = static_cast<int>(skill); }
    else if (stat == 10 && skill == 0x23) { k = Kind::Main; idx = 0; }
    else return -2;
    for (int i = 0; i < kNumTrees; ++i)
        if (kTrees[i].kind == k && kTrees[i].idx == idx) return i;
    return -2;
}

bool PerkRange(void* soul, void**& b, void**& e)
{
    b = At<void**>(soul, 0x798);
    e = At<void**>(soul, 0x7A0);
    if (!b || !e || e < b || (e - b) > 4096) return false;
    return true;
}

int LevelOf(void* soul, const Tree& t)
{
    switch (t.kind) {
        case Kind::Stat:  return At<int>(soul, 0x56C + 8 * static_cast<std::size_t>(t.idx));
        case Kind::Skill: return At<int>(soul, 0x5E8 + 8 * static_cast<std::size_t>(t.idx));
        default: {
            const float f = f_derived(soul, 0x1C, 0);
            return static_cast<int>(std::floor(f + 0.0001f));
        }
    }
}

void FmtGuid(const void* g, char* out, std::size_t n)
{
    const auto* b = static_cast<const unsigned char*>(g);
    std::uint32_t d1; std::uint16_t d2, d3;
    std::memcpy(&d1, b, 4); std::memcpy(&d2, b + 4, 2); std::memcpy(&d3, b + 6, 2);
    std::snprintf(out, n, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", d1, d2, d3,
                  b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

// ---- the tick ----------------------------------------------------------------------------------
void TickBody()
{
    if (g_mode <= 0 || !g_ready) return;
    const double now = Now();
    if (now < g_nextTick) return;
    g_nextTick = now + 0.2;
    if (g_loadAt >= 0.0 && now - g_loadAt < 3.0) return;      // let a fresh load settle

    void* soul = GetSoul();
    if (!soul) { Gate(1, "no player soul"); return; }
    auto* slots = At<std::uint16_t*>(soul, 0x7B0);
    if (!slots) { Gate(2, "no point block [soul+0x7B0]"); return; }
    void** b; void** e;
    if (!PerkRange(soul, b, e)) { Gate(3, "perk list not readable"); return; }
    g_lastGate = 0;

    int spent[kNumTrees] = {};
    int unclassified = 0, unresolved = 0;
    for (void** p = b; p < e; ++p) {
        void* perk = *p;
        if (!perk) continue;
        const void* def = At<const void*>(perk, 0x08);
        if (!def) { ++unresolved; continue; }
        const int t = TreeOf(def);
        if (t >= 0) ++spent[t];
        else if (t == -2) ++unclassified;
    }

    const bool dump = g_dumpPending > 0;
    if (dump) {
        --g_dumpPending;
        PTP_LOG("---- mode=%d (%s) perks=%d unresolved=%d other-tree=%d ----", g_mode,
                g_mode == 2 ? "ACTIVE" : "PREVIEW", static_cast<int>(e - b), unresolved, unclassified);
    } else if (unclassified != g_unclassified || unresolved != g_unresolved) {
        PTP_LOG("perks: unresolved=%d other-tree=%d", unresolved, unclassified);
    }
    g_unclassified = unclassified; g_unresolved = unresolved;

    for (int i = 0; i < kNumTrees; ++i) {
        const Tree& t = kTrees[i];
        const int level = LevelOf(soul, t);
        if (level < 0 || level > 1000) continue;                 // not a sane level: leave the tree alone
        std::uint16_t* slot = Ptr<std::uint16_t>(slots, SlotOff(t));
        const int have = *slot;
        int desired = Target(t, level) - spent[i];
        if (desired < 0) desired = 0;
        const TreeState s{level, spent[i], have, desired};
        const TreeState& o = g_last[i];
        const bool changed = !g_haveLast || o.level != s.level || o.spent != s.spent || o.slot != s.slot || o.desired != s.desired;
        if (g_mode == 2 && have != desired && have <= 1000) {
            *slot = static_cast<std::uint16_t>(desired);
            PTP_LOG("SET  %-13s level=%3d spent=%2d/%2d target=%2d points %d -> %d", t.name, level, spent[i],
                    Total(t), Target(t, level), have, desired);
        } else if (dump || (changed && have != desired)) {
            PTP_LOG("%s %-13s level=%3d spent=%2d/%2d target=%2d points now=%d want=%d", g_mode == 2 ? "ACTV" : "PREV",
                    t.name, level, spent[i], Total(t), Target(t, level), have, desired);
        }
        g_last[i] = TreeState{level, spent[i], (g_mode == 2) ? desired : have, desired};
    }
    g_haveLast = true;
}

bool g_tickFault = false;
void SafeTick()
{
    if (g_tickFault) return;
    __try { TickBody(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_tickFault = true; PTP_LOG("tick faulted -- plugin disabled for this run"); }
}
void PollCommands();
void Tick()
{
    PollCommands();
    SafeTick();
    KCSE::GetTaskInterface()->AddTask(&Tick);
}

// ---- reset (console) --------------------------------------------------------------------------
struct Guid16 { unsigned char b[16]; };
void ResetBody()
{
    void* soul = GetSoul();
    if (!soul) { PTP_LOG("reset: no player soul (load a save first)"); return; }
    void** b; void** e;
    if (!PerkRange(soul, b, e)) { PTP_LOG("reset: perk list not readable"); return; }
    static Guid16 ids[4096];
    static int    trees[4096];
    int n = 0;
    for (void** p = b; p < e && n < 4096; ++p) {
        void* perk = *p;
        if (!perk) continue;
        const void* def = At<const void*>(perk, 0x08);
        if (!def) continue;
        const int t = TreeOf(def);
        if (t < 0) continue;
        std::memcpy(ids[n].b, Ptr<unsigned char>(perk, 0x10), 16);
        trees[n] = t;
        ++n;
    }
    const bool doIt = g_mode == 2;
    PTP_LOG("reset (%s): %d tree perks", doIt ? "REMOVING" : "PREVIEW only, nothing removed", n);
    int ok = 0;
    for (int i = 0; i < n; ++i) {
        char g[48]; FmtGuid(ids[i].b, g, sizeof g);
        if (doIt) {
            const bool r = f_remove(Ptr<void>(soul, 0x758), ids[i].b);
            ok += r ? 1 : 0;
            PTP_LOG("  remove %-13s %s %s", kTrees[trees[i]].name, g, r ? "ok" : "FAILED");
        } else {
            PTP_LOG("  would remove %-13s %s", kTrees[trees[i]].name, g);
        }
    }
    if (doIt) PTP_LOG("reset done: %d/%d removed; points are recomputed on the next tick", ok, n);
    g_dumpPending = 1;
}
void SafeReset()
{
    __try { ResetBody(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { PTP_LOG("reset faulted"); }
}
int g_cmdReset = 0;         // console: ptp_reset 1
int g_cmdDump = 0;          // console: ptp_dump 1
void PollCommands()
{
    if (g_cmdDump) { g_cmdDump = 0; g_dumpPending = 1; g_nextTick = 0.0; }
    if (g_cmdReset) { g_cmdReset = 0; SafeReset(); }
}

void ReadIni()
{
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(&ReadIni), &self);
    char path[MAX_PATH] = {};
    if (!GetModuleFileNameA(self, path, MAX_PATH)) return;
    char* slash = std::strrchr(path, '\\');
    if (!slash) return;
    std::strcpy(slash + 1, "PerkTreePoints.ini");
    g_mode = static_cast<int>(GetPrivateProfileIntA("PerkTreePoints", "Mode", 1, path));
    if (g_mode < 0 || g_mode > 2) g_mode = 1;
}

bool g_registered = false;

}  // namespace

KCSE_PLUGIN_INFO("PerkTreePoints", "zz_levelcap modpack", 4);
KCSE_PLUGIN_LOAD(kcse)
{
    const std::uint32_t stamp = REL::Module::get().timestamp();
    if (stamp != kGameStamp) {
        PTP_LOG("WHGame build %08X is not 1.5.6 (%08X) -- staying off", stamp, kGameStamp);
        return true;
    }
    ReadIni();
    f_derived = reinterpret_cast<DerivedFn>(REL::ID(17).address());
    f_remove  = reinterpret_cast<RemoveFn>(REL::Offset(kRemovePerk).address());
    g_ready = f_derived && f_remove;
    KCSE::GetTaskInterface()->AddTask(&Tick);
    kcse->GetMessagingInterface()->RegisterListener([](KCSE::Message* msg) {
        auto* env = SSystemGlobalEnvironment::GetInstance();
        if (!env) return;
        if (msg->type == KCSE::IMessagingInterface::kMessage_DataLoaded && !g_registered && env->pConsole) {
            g_registered = true;
            env->pConsole->RegisterCVarInt("ptp_mode", &g_mode, g_mode, VF_NULL,
                "PerkTreePoints: 0 off, 1 preview (log only), 2 active (writes perk points)");
            env->pConsole->RegisterCVarInt("ptp_dump", &g_cmdDump, 0, VF_NULL, "PerkTreePoints: 1 = log every tree now");
            env->pConsole->RegisterCVarInt("ptp_reset", &g_cmdReset, 0, VF_NULL,
                "PerkTreePoints: 1 = remove all bought tree perks (mode 2); in mode 1 only lists them");
        }
        if (msg->type == KCSE::IMessagingInterface::kMessage_LoadGame ||
            msg->type == KCSE::IMessagingInterface::kMessage_NewGame) {
            g_loadAt = Now();
            g_haveLast = false;
            g_dumpPending = 1;
        }
    });
    PTP_LOG("v1.6 loaded: mode=%d (%s), %d trees", g_mode, g_mode == 2 ? "ACTIVE" : g_mode == 1 ? "PREVIEW" : "off", kNumTrees);
    return true;
}
