// StatScale -- keeps the game's "relative" stat math at vanilla scale under zz_levelcap (KCD2 1.5.6 Steam,
// WHGame 0x6A350E20).
//
// zz_levelcap raises the RPG param StatCap from 30 to 100.  WHGame divides by StatCap where it turns a stat into a
// 0..1 share, so every such effect got ~3.3x weaker per point (test 2026-12-02: charisma 34.54 gave relative
// charisma 0.3454 = 34.54 / 100; vanilla 34.54 / 30 = 1.15, the wedding wants > 0.5).  Readers of StatCap found in
// WHGame (all 9 reads through the RPG param getter 0x649D30, field +0x138):
//   * derived stat 1 RelativeCharisma = Charisma / StatCap                    (dispatcher 0x648E54, read 0x648FB0)
//   * stat share helper 0x6486B0: min(max(x,0), StatCap) / StatCap            (reads 0x648740 clamp, 0x64875A div)
//     31 callers - derived stats MaxHealthyStamina, ArmorLoad, NormalizedRunSpeedBase, RelativeMovementSpeedAddition,
//     DefaultMorale, MoraleContextFadingMod, UnconsciousnessFadeoutSpeed, FallDamageMultiplier and ~12 engine
//     routines
//   * level caps / clamps (0x468DB9, 0x469E1B, 0xC658AA, 0xFA315C), a UI max (0x55CDF4) and a lerp that uses its
//     own params for the stats it is called with (0x2D27A69) - left alone.
// The divisors (and in mode 1 the clamp) become the vanilla cap, so a stat counts as much per point as in vanilla.
//
// StatScale.ini next to the DLL, [StatScale]:
//   Mode=1  vanilla: shares are min(x,30)/30 (exactly vanilla; stats above 30 add nothing to these shares)
//   Mode=2  extend : shares are min(x,StatCap)/30 (vanilla slope, keeps growing past 30 - shares can exceed 1)
//   Mode=0  off
//   VanillaCap=30
// Relative charisma has no clamp in vanilla either; it is Charisma/30 in modes 1 and 2.
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "KCSE/KCSEAPI.h"
#include "crysystem/SSystemGlobalEnvironment.h"
#include "REL.h"

namespace {

#define SS_LOG(fmt, ...) do { \
    if (auto* _env = SSystemGlobalEnvironment::GetInstance(); _env && _env->pLog) \
        _env->pLog->LogAlways("[StatScale] " fmt, ##__VA_ARGS__); \
} while (0)

constexpr std::uint32_t kGameStamp = 0x6A350E20;

struct Patch {
    std::size_t rva;
    std::uint8_t orig[6];
    std::uint8_t opcode;    // mov r32, imm32 for the register the original loads
    bool clamp;             // only in mode 1
    const char* what;
};
const Patch kPatches[] = {
    {0x648FB0, {0x8B, 0x88, 0x38, 0x01, 0x00, 0x00}, 0xB9, false, "RelativeCharisma divisor"},
    {0x64875A, {0x8B, 0x88, 0x38, 0x01, 0x00, 0x00}, 0xB9, false, "stat share divisor"},
    {0x648740, {0x8B, 0x80, 0x38, 0x01, 0x00, 0x00}, 0xB8, true,  "stat share clamp"},
};

int g_mode = 1;
int g_cap = 30;
char g_log[512] = {};

void ReadIni()
{
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCSTR>(&ReadIni), &self);
    char path[MAX_PATH] = {};
    if (!GetModuleFileNameA(self, path, MAX_PATH)) return;
    char* slash = std::strrchr(path, '\\');
    if (!slash) return;
    std::strcpy(slash + 1, "StatScale.ini");
    g_mode = static_cast<int>(GetPrivateProfileIntA("StatScale", "Mode", 1, path));
    g_cap = static_cast<int>(GetPrivateProfileIntA("StatScale", "VanillaCap", 30, path));
    if (g_mode < 0 || g_mode > 2) g_mode = 1;
    if (g_cap < 1 || g_cap > 1000) g_cap = 30;
}

int Apply()
{
    const std::uintptr_t base = REL::Module::get().base();
    int done = 0;
    for (const auto& p : kPatches) {
        if (p.clamp && g_mode != 1) continue;
        auto* at = reinterpret_cast<const std::uint8_t*>(base + p.rva);
        if (std::memcmp(at, p.orig, sizeof(p.orig)) != 0) {
            std::snprintf(g_log + std::strlen(g_log), sizeof(g_log) - std::strlen(g_log), " %s: bytes differ, skipped;", p.what);
            continue;
        }
        std::uint8_t code[6] = {p.opcode, 0, 0, 0, 0, 0x90};
        std::memcpy(code + 1, &g_cap, 4);
        REL::safe_write(base + p.rva, code, sizeof(code));
        std::snprintf(g_log + std::strlen(g_log), sizeof(g_log) - std::strlen(g_log), " %s;", p.what);
        ++done;
    }
    return done;
}

}  // namespace

KCSE_PLUGIN_INFO("StatScale", "zz_levelcap modpack", 1);
KCSE_PLUGIN_LOAD(kcse)
{
    const std::uint32_t stamp = REL::Module::get().timestamp();
    if (stamp != kGameStamp) {
        SS_LOG("WHGame build %08X is not 1.5.6 (%08X) -- staying off", stamp, kGameStamp);
        return true;
    }
    ReadIni();
    int done = 0;
    if (g_mode != 0) done = Apply();
    kcse->GetMessagingInterface()->RegisterListener([](KCSE::Message* msg) {
        if (msg->type == KCSE::IMessagingInterface::kMessage_DataLoaded)
            SS_LOG("mode %d (%s), divisor %d:%s", g_mode, g_mode == 1 ? "vanilla" : g_mode == 2 ? "extend" : "off",
                   g_cap, g_log[0] ? g_log : " nothing patched");
    });
    (void)done;
    return true;
}
