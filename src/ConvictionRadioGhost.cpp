// ConvictionRadioGhost - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe retail
// 1.04 and the Ubisoft Connect 2015 build; other builds: nothing is patched).
//
// 1. No ghost radio voices. When a guard speaks a radio bark ("Command, checking it out", "Moving to
//    your position", ...), the game plays the line twice: on the speaker, and on the radio of a second
//    guard (the receiver). If the speaker dies mid-line, vanilla stops only the speaker's copy, so the line
//    keeps playing from the receiver's radio: a dead man talking. This mod stops the receiver's copy too.
// 2. A cut-off radio call is suspicious. When that happens, the receiver gets the game's own
//    AI_INTERRUPTED_RADIO_CALL event (the one vanilla sends when a guard dies mid "contact!" call) at the
//    speaker's position. Vanilla reacts to that event with a startle only; when no other mod has given it
//    an investigation, its reaction is copied from another event's
//    (default: AI_HEAR_NPC_HURT) as soon as each level's reaction table is built.
//
// How the game works (see notes\radio-barks.md for the full write-up):
//   UEAIBarkManager (vtable 0x1063F54). Radio relay state:
//     +0x130 speaker pawn, +0x134 receiver pawn, +0x13C bark entry id, +0x140 USound*,
//     +0x158 bit0 "HQ" bark (only the receiver speaks).
//   Active bark entry: +0x00 id, +0x0C pawn, +0x10 USound*, +0x1C bit2 line (nearly) over.
//   Bark tick 0x6C2D10 calls 0x6C15A3(entry) for each bark (the call at 0x6C2DA4 is hooked). When the
//   speaker is dead, 0x6C15A3 stops the sound on the speaker and calls vfunc +0xE4 (end radio, which
//   clears the relay), but never vfunc +0xE8 (0x6BFF7E), which also stops the receiver's copy.
//   AI event (0x3C bytes): +0x00 type, +0x08 location (the investigation point; the +0x14 actor's
//   location only when it is 0,0,0), +0x14 instigator (player pawn), +0x18 source controller, +0x28
//   flags (bit0 always, bit1 receiver not alerted). Delivered with 0x5121E3(controller, &event, 0, 0)
//   like 0x60C75D does. Controller = pawn + 0xA38.
//   Reaction (diversion) table: [AIManager + 0x5AC] (TArray, +0x5B0 count), 0x38-byte rows built from
//   aiconfig.ini m_astDiversionList by 0x586D99 (called once per level, from 0x591102, which is hooked).
//   Index = soldierClass * 256 + eventType. Row +0x00 class, +0x03 eInvestigateType (0 = IT_None),
//   +0x04 event type, +0x07 eCitReaction, +0x0C fRange, +0x10 fCitRange, +0x28 iPriority.
// Co-op: both PCs run the whole simulation (lockstep). Every decision here reads only bark and relay
// state that vanilla's own AI already runs on (with SyncSim up, bark end ignores local stops and skips
// the audio-position check), never what this PC's audio is playing.
// Every address is checked against its expected bytes first; on any mismatch nothing is patched.
// Addresses in comments are retail 1.04 ones.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <share.h>
#include "scc.h"

using scc::g_log;
using scc::IsGameProcess;
using scc::OpenLog;
using scc::Log;
using scc::CheckBytes;

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR): scc::VA(retail 1.04, Ubisoft Connect).
// 0 on any other build (Install() then patches nothing).
// ---------------------------------------------------------------------------------------------
const DWORD CALL_BarkUpdate = scc::VA(0x006C2DA4, 0x006C3159);   // call 0x6C15A3 inside the bark manager tick
const DWORD FN_BarkUpdate = scc::VA(0x006C15A3, 0x006C1958);     // int __thiscall(mgr, entry, int)
const DWORD CALL_DivBuild = scc::VA(0x00591102, 0x0059161C);     // call 0x586D99 in level start
const DWORD FN_DivBuild = scc::VA(0x00586D99, 0x005872D5);       // void __thiscall(aiManager)
const DWORD VT_AIBarkManager = scc::VA(0x01063F54, 0x01063FBC);
constexpr DWORD SLOT_RadioStop = 0xE8;          // 0x6BFF7E: stop receiver copy + end radio
const DWORD FN_RadioStop = scc::VA(0x006BFF7E, 0x006C0415);
constexpr DWORD SLOT_RadioEnd = 0xE4;
const DWORD FN_RadioEnd = scc::VA(0x006BFEF4, 0x006C038B);
const DWORD FN_AIManager = scc::VA(0x005817C7, 0x00581D3F);      // AEAIManager* __cdecl()
const DWORD FN_PostEvent = scc::VA(0x005121E3, 0x00512976);      // bool __thiscall(controller, event*, int, int)

constexpr DWORD MGR_Level = 0x2C;          // LevelInfo (+0x7FC game info)
constexpr DWORD MGR_Receiver = 0x134;
constexpr DWORD MGR_EntryId = 0x13C;
constexpr DWORD MGR_RadioFlags = 0x158;
constexpr DWORD ENTRY_Id = 0x00;
constexpr DWORD ENTRY_Pawn = 0x0C;
constexpr DWORD ENTRY_Sound = 0x10;
constexpr DWORD ENTRY_State = 0x1C;        // & 4 = line over (or within 0.1 s of its end, offline)
constexpr DWORD ACTOR_Flags64 = 0x64;      // & 0x100000 = player pawn
constexpr DWORD ACTOR_Location = 0x94;
constexpr DWORD PAWN_Controller = 0xA38;
constexpr DWORD CTRL_Pawn = 0x5D0;
constexpr DWORD CTRL_Brain = 0x5E8;
constexpr DWORD CTRL_Alertness = 0xBE0;    // object, vfunc +0x108 != 0 = alerted
constexpr DWORD LI_GameInfo = 0x7FC;
constexpr DWORD LI_TimeSeconds = 0x688;
constexpr DWORD GI_Players = 0x3C0;        // TArray of player controllers
constexpr DWORD PC_Pawn = 0x388;
constexpr DWORD AIM_Diversions = 0x5AC;    // TArray {data, num, max}
constexpr DWORD VSLOT_IsDead = 0x2D0;
constexpr DWORD VSLOT_IsAlerted = 0x108;

constexpr int EV_InterruptedRadioCall = 0xFC;
constexpr DWORD DIV_RowSize = 0x38;
constexpr int DIV_Classes = 5;
constexpr DWORD ROW_Class = 0x00;
constexpr DWORD ROW_InvestigateType = 0x03;
constexpr DWORD ROW_Event = 0x04;
constexpr DWORD ROW_CitReaction = 0x07;
constexpr DWORD ROW_Range = 0x0C;
constexpr DWORD ROW_CitRange = 0x10;
constexpr DWORD ROW_Priority = 0x28;
constexpr BYTE IT_None = 0;

struct Sig {
    DWORD va;
    const char* hex;
    const char* what;
    const char* ubiHex;  // the Ubisoft Connect bytes where they differ (an embedded address); null = same as hex
};

const char* SigHex(const Sig& s) {
    return (s.ubiHex && scc::GameBuild() == scc::BUILD_UBI2015) ? s.ubiHex : s.hex;
}

// "??" = wildcard.
const Sig kSigs[] = {
    {CALL_BarkUpdate, "E8 FA E7 FF FF", "call BarkUpdate in the bark tick"},
    {FN_BarkUpdate, "55 8B EC 83 EC 24 53 56 8B 75 08 57", "UEAIBarkManager::UpdateBark"},
    {CALL_DivBuild, "E8 92 5C FF FF", "call BuildDiversions in level start", "E8 B4 5C FF FF"},
    {FN_DivBuild, "55 8B EC 83 EC 10 53 56 57 8B F1 8D BE AC 05 00", "BuildDiversions (+0x5AC table)"},
    {FN_RadioStop, "56 8B F1 8B 86 34 01 00 00 85 C0 57", "UEAIBarkManager::StopRadio (+0x134 receiver)"},
    {FN_RadioEnd, "56 8B F1 8B 8E 30 01 00 00 57 33 FF", "UEAIBarkManager::EndRadio (+0x130 speaker)"},
    {FN_AIManager, "E8 69 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3", "GetAIManager",
     "E8 65 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3"},
    {FN_PostEvent, "55 8B EC 8B 89 E8 05 00 00 83 EC 10", "AIController::PostEvent (+0x5E8 brain)"},
    // Field offsets, confirmed by the instructions that use them:
    {scc::VA(0x006BFF48, 0x006C03DF), "8B 4C 24 0C 8B 09 8D 86 3C 01 00 00 3B 08 75 21 83 A6 58 01 00 00 FC", "mgr+0x13C entry id, +0x158 flags"},
    {scc::VA(0x006C15D7, 0x006C198C), "F6 46 1C 04 8B 5E 0C 89 45 FC 75 68 F6 46 24 02 74 62 85 DB 8B 4E 10", "entry+0xC pawn, +0x10 sound, +0x1C"},
    {scc::VA(0x006C15F7, 0x006C19AC), "85 C0 75 3E 39 05 C4 DF 42 01 75 48", "near-end check skipped under SyncSim",
     "85 C0 75 3E 39 05 84 F0 42 01 75 48"},
    {scc::VA(0x006C164B, 0x006C1A00), "85 DB 74 29 8B 03 8B CB FF 90 D0 02 00 00", "pawn vfunc +0x2D0 is dead"},
    {scc::VA(0x006C1DFB, 0x006C21B0), "8B 47 2C 8B 80 FC 07 00 00 33 DB 39 98 C4 03 00 00", "mgr+0x2C -> +0x7FC -> +0x3C4 players"},
    {scc::VA(0x006C1E11, 0x006C21C6), "8B 80 C0 03 00 00 8B 4D 08 8B 04 88 8B 88 88 03 00 00", "players +0x3C0, pawn +0x388"},
    {scc::VA(0x0060C78B, 0x0060C976), "C7 45 98 FC 00 00 00 8B B0 D0 05 00 00 81 C6 94 00 00 00", "event 0xFC, ctrl+0x5D0 pawn, +0x94 location"},
    {scc::VA(0x0060CA3B, 0x0060CC26), "8B 45 FC 8B 88 E0 0B 00 00 8B 01 FF 90 08 01 00 00 85 C0", "ctrl+0xBE0 vfunc +0x108 alerted"},
    {scc::VA(0x00638638, 0x006387FB), "8B 89 38 0A 00 00", "pawn+0xA38 controller"},
    {scc::VA(0x007E26AC, 0x007E2B72), "8B 41 14 85 C0 74 09 F7 40 64 00 00 10 00", "event+0x14 player instigator"},
    {scc::VA(0x004C948D, 0x004C989E), "56 8B F1 57 8D 7E 08 8B CF E8 89 C2 F9 FF 85 C0 74 0D 8B 46 14", "event+0x8 location, +0x14 fallback",
     "56 8B F1 57 8D 7E 08 8B CF E8 12 C4 F9 FF 85 C0 74 0D 8B 46 14"},
    {scc::VA(0x00581E2F, 0x00582352), "0F B6 81 CC 05 00 00 C1 E0 08 03 44 24 04 6B C0 38 03 81 AC 05 00 00 C2 04 00", "diversion row = class*256+type, 0x38, +0x5AC"},
    {scc::VA(0x00581F18, 0x0058243B), "0F B6 40 03 C2 04 00", "row+0x3 investigate type"},
    {scc::VA(0x00581ECB, 0x005823EE), "D9 40 0C C2 04 00", "row+0xC range"},
};

// scc::InstallLevelGen() only knows the retail site. The same shared hook on the Ubisoft Connect exe:
// LoadMap's call 0x7A1D92 -> 0x7955A6 (retail 0x7A186A -> 0x795364). Belongs in scc.h.
bool InstallLevelGen() {
    if (scc::GameBuild() != scc::BUILD_UBI2015) return scc::InstallLevelGen();
    scc::LevelShared* s = scc::LevelBlock();
    if (!s) return false;
    if (s->hooked) return true;
    scc::PatchLock lock;
    if (s->hooked) return true;
    int r = scc::ChainCall5(0x007A1D92, 0x007955A6, reinterpret_cast<void*>(&scc::LevelLoadStub), &scc::g_levelNext);
    if (r > 0) s->hooked = 1;
    return r > 0;
}

// ---------------------------------------------------------------------------------------------
// Config / log
// ---------------------------------------------------------------------------------------------
struct Config {
    bool stopGhost = true;
    bool suspicion = true;
    int reaction = 0x1A;   // event whose reaction is copied onto AI_INTERRUPTED_RADIO_CALL; 0 = vanilla
    bool log = true;
};
Config g_cfg;
char g_dir[MAX_PATH];

void LoadConfig() {
    char ini[MAX_PATH];
    snprintf(ini, sizeof(ini), "%s\\ConvictionRadioGhost.ini", g_dir);
    g_cfg.stopGhost = GetPrivateProfileIntA("MAIN", "StopGhostRadio", 1, ini) != 0;
    g_cfg.suspicion = GetPrivateProfileIntA("MAIN", "Suspicion", 1, ini) != 0;
    char buf[32];
    GetPrivateProfileStringA("MAIN", "SuspicionReaction", "0x1A", buf, sizeof(buf), ini);
    g_cfg.reaction = (int)strtoul(buf, nullptr, 0);
    if (g_cfg.reaction < 0 || g_cfg.reaction > 0xFF || g_cfg.reaction == EV_InterruptedRadioCall) g_cfg.reaction = 0;
    g_cfg.log = GetPrivateProfileIntA("MAIN", "Log", 1, ini) != 0;
}

// ---------------------------------------------------------------------------------------------
// Game calls (__thiscall called through __fastcall with a dummy edx)
// ---------------------------------------------------------------------------------------------
using BarkUpdateFn = int(__fastcall*)(BYTE* mgr, void*, BYTE* entry, int arg);
using DivBuildFn = void(__fastcall*)(BYTE* aim, void*);
using RadioStopFn = void(__fastcall*)(BYTE* mgr, void*, BYTE* entry);
using AIManagerFn = BYTE*(__cdecl*)();
using PostEventFn = bool(__fastcall*)(BYTE* ctrl, void*, BYTE* ev, int, int);
using IsDeadFn = int(__fastcall*)(BYTE* pawn, void*);
using IsAlertedFn = int(__fastcall*)(BYTE* obj, void*);

const auto g_origBarkUpdate = reinterpret_cast<BarkUpdateFn>(FN_BarkUpdate);
const auto g_origDivBuild = reinterpret_cast<DivBuildFn>(FN_DivBuild);

template <class T>
T& At(BYTE* p, DWORD off) {
    return *reinterpret_cast<T*>(p + off);
}

template <class Fn>
Fn VCall(BYTE* obj, DWORD slot) {
    return reinterpret_cast<Fn>((*reinterpret_cast<DWORD**>(obj))[slot / 4]);
}

bool IsDead(BYTE* pawn) {
    return VCall<IsDeadFn>(pawn, VSLOT_IsDead)(pawn, nullptr) != 0;
}

BYTE* ControllerOf(BYTE* pawn) {
    BYTE* c = At<BYTE*>(pawn, PAWN_Controller);
    return (c && At<BYTE*>(c, CTRL_Pawn) == pawn) ? c : nullptr;
}

float Dist2(BYTE* a, BYTE* b) {
    const float* p = reinterpret_cast<const float*>(a + ACTOR_Location);
    const float* q = reinterpret_cast<const float*>(b + ACTOR_Location);
    float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
    return dx * dx + dy * dy + dz * dz;
}

// Living player pawn closest to the speaker (most likely the one who killed him).
BYTE* NearestPlayer(BYTE* mgr, BYTE* speaker) {
    BYTE* level = At<BYTE*>(mgr, MGR_Level);
    if (!level) return nullptr;
    BYTE* gi = At<BYTE*>(level, LI_GameInfo);
    if (!gi) return nullptr;
    BYTE** pcs = At<BYTE**>(gi, GI_Players);
    int n = At<int>(gi, GI_Players + 4);
    BYTE* best = nullptr;
    float bestD = 3.4e38f;
    for (int i = 0; pcs && i < n && i < 8; ++i) {
        BYTE* pawn = pcs[i] ? At<BYTE*>(pcs[i], PC_Pawn) : nullptr;
        if (!pawn || !(At<DWORD>(pawn, ACTOR_Flags64) & 0x100000) || IsDead(pawn)) continue;
        float d = Dist2(pawn, speaker);
        if (d < bestD) {
            bestD = d;
            best = pawn;
        }
    }
    return best;
}

// ---------------------------------------------------------------------------------------------
// Reaction table
// ---------------------------------------------------------------------------------------------
// The current level's table, and per soldier class the AI_INTERRUPTED_RADIO_CALL row as the game built
// it and as this plugin wrote it, so a reload can put it back.
BYTE* g_divTable = nullptr;
bool g_rowSaved[DIV_Classes];
BYTE g_origRows[DIV_Classes][DIV_RowSize];
BYTE g_newRows[DIV_Classes][DIV_RowSize];

BYTE* DivTable(BYTE* aim, int* count) {
    BYTE* tbl = At<BYTE*>(aim, AIM_Diversions);
    *count = At<int>(aim, AIM_Diversions + 4);
    return (tbl && *count >= 256) ? tbl : nullptr;
}

// Gives AI_INTERRUPTED_RADIO_CALL the guard reaction of event g_cfg.reaction (an investigation instead
// of a startle). The row keeps its own soldier class, event type, priority, huge range (1e10, so the
// receiver reacts wherever he is) and civilian reaction. Rows another mod already turned into an
// investigation (eInvestigateType != IT_None) are left alone.
void PatchDiversion() {
    if (!g_divTable || !g_cfg.suspicion || !g_cfg.reaction) return;
    BYTE* aim = reinterpret_cast<AIManagerFn>(FN_AIManager)();
    int count = 0;
    if (!aim || DivTable(aim, &count) != g_divTable) return;
    int done = 0, other = 0;
    for (int c = 0; c < DIV_Classes && (c + 1) * 256 <= count; ++c) {
        if (g_rowSaved[c]) continue;
        BYTE* dst = g_divTable + (c * 256 + EV_InterruptedRadioCall) * DIV_RowSize;
        BYTE* src = g_divTable + (c * 256 + g_cfg.reaction) * DIV_RowSize;
        // Rows that were never filled from the INI hold event type 0; leave those alone.
        if (dst[ROW_Event] != EV_InterruptedRadioCall || src[ROW_Event] != g_cfg.reaction) continue;
        if (dst[ROW_InvestigateType] != IT_None) {
            ++other;
            continue;
        }
        BYTE row[DIV_RowSize];
        memcpy(row, src, DIV_RowSize);
        row[ROW_Class] = dst[ROW_Class];
        row[ROW_Event] = dst[ROW_Event];
        row[ROW_CitReaction] = dst[ROW_CitReaction];
        memcpy(row + ROW_Range, dst + ROW_Range, 4);
        memcpy(row + ROW_CitRange, dst + ROW_CitRange, 4);
        memcpy(row + ROW_Priority, dst + ROW_Priority, 4);
        memcpy(g_origRows[c], dst, DIV_RowSize);
        memcpy(dst, row, DIV_RowSize);
        memcpy(g_newRows[c], row, DIV_RowSize);
        g_rowSaved[c] = true;
        ++done;
    }
    if (done || other)
        Log("Diversion table %p: AI_INTERRUPTED_RADIO_CALL reacts like event 0x%02X in %d class rows; %d already "
            "investigate (another mod), left alone", g_divTable, g_cfg.reaction, done, other);
}

// Puts back the rows PatchDiversion changed (only rows that still hold what it wrote).
void RestoreDiversion() {
    if (!g_divTable) return;
    BYTE* aim = reinterpret_cast<AIManagerFn>(FN_AIManager)();
    int count = 0;
    bool live = aim && DivTable(aim, &count) == g_divTable;
    int done = 0;
    for (int c = 0; c < DIV_Classes; ++c) {
        if (!g_rowSaved[c]) continue;
        g_rowSaved[c] = false;
        if (!live || (c + 1) * 256 > count) continue;
        BYTE* dst = g_divTable + (c * 256 + EV_InterruptedRadioCall) * DIV_RowSize;
        if (memcmp(dst, g_newRows[c], DIV_RowSize)) continue;
        memcpy(dst, g_origRows[c], DIV_RowSize);
        ++done;
    }
    if (done) Log("Diversion table %p: AI_INTERRUPTED_RADIO_CALL reaction restored (%d class rows)", g_divTable, done);
}

// The last cut-off line handled (once per line). Keyed by heap addresses, so it is cleared on every new
// level and checkpoint reload: a match against another map's pawn could differ between the co-op PCs.
DWORD g_lastId = 0;
BYTE* g_lastSpeaker = nullptr;
scc::LevelWatch g_lastWatch;

void ForgetLastLine() {
    g_lastId = 0;
    g_lastSpeaker = nullptr;
}

// A new level's table: forget the old one's rows and patch this one before any event is sent.
void OnTableBuilt(BYTE* aim) {
    int count = 0;
    g_divTable = DivTable(aim, &count);
    memset(g_rowSaved, 0, sizeof(g_rowSaved));
    ForgetLastLine();
    PatchDiversion();
}

void __fastcall Hook_DivBuild(BYTE* aim, void*) {
    g_origDivBuild(aim, nullptr);
    __try {
        if (aim) OnTableBuilt(aim);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_divTable = nullptr;
        Log("Exception patching the diversion table; this level keeps the game's reaction");
    }
}

// ---------------------------------------------------------------------------------------------
// Radio
// ---------------------------------------------------------------------------------------------
void SendRadioCut(BYTE* mgr, BYTE* speaker, BYTE* receiver) {
    if (IsDead(receiver)) return;
    BYTE* ctrl = ControllerOf(receiver);
    if (!ctrl || !At<BYTE*>(ctrl, CTRL_Brain) || !At<BYTE*>(ctrl, CTRL_Alertness)) return;
    // The perception code dereferences the event's target actor, so only send with a player to point at.
    BYTE* player = NearestPlayer(mgr, speaker);
    if (!player) {
        Log("  no living player pawn found; no suspicion event");
        return;
    }
    BYTE ev[0x3C] = {};
    At<int>(ev, 0x00) = EV_InterruptedRadioCall;
    memcpy(ev + 0x08, speaker + ACTOR_Location, 12);  // investigation point: where he died
    At<BYTE*>(ev, 0x14) = player;
    At<BYTE*>(ev, 0x18) = ControllerOf(speaker);
    BYTE* alert = At<BYTE*>(ctrl, CTRL_Alertness);
    bool alerted = VCall<IsAlertedFn>(alert, VSLOT_IsAlerted)(alert, nullptr) != 0;
    At<DWORD>(ev, 0x28) = 1 | (alerted ? 0 : 2);
    bool ok = reinterpret_cast<PostEventFn>(FN_PostEvent)(ctrl, nullptr, ev, 0, 0);
    Log("  AI_INTERRUPTED_RADIO_CALL -> receiver %p (controller %p, %s): %s", receiver, ctrl,
        alerted ? "alerted" : "not alerted", ok ? "sent" : "no brain");
}

int g_faults = 0;  // logged, never latched: a per-PC "off" switch would split a co-op session

// Runs before vanilla's per-bark update. The speaker of the current radio relay died while the relay
// still holds his line (vanilla is about to end it without stopping the receiver's copy): end the relay
// the full way, then make the receiver suspicious. A relay only starts once its bark has started
// (0x6C1770), so the line was playing. Vanilla also leaves ONO_DIE barks alone here; retail never relays
// those (m_RadioBarkList).
void OnBarkUpdate(BYTE* mgr, BYTE* entry) {
    if (!g_cfg.stopGhost && !g_cfg.suspicion) return;
    BYTE* pawn = At<BYTE*>(entry, ENTRY_Pawn);
    BYTE* receiver = At<BYTE*>(mgr, MGR_Receiver);
    if (!pawn || !receiver || receiver == pawn || !At<void*>(entry, ENTRY_Sound)) return;
    if (At<DWORD>(mgr, MGR_EntryId) != At<DWORD>(entry, ENTRY_Id)) return;  // not the relayed line
    if (At<DWORD>(mgr, MGR_RadioFlags) & 1) return;                          // HQ line, no speaker
    if (!IsDead(pawn)) return;
    // Once per cut-off line (matters with StopGhostRadio=0, where the relay is left to vanilla).
    BYTE* level = At<BYTE*>(mgr, MGR_Level);
    if (g_lastWatch.Changed(level, level ? At<float>(level, LI_TimeSeconds) : 0.0f)) ForgetLastLine();
    if (At<DWORD>(entry, ENTRY_Id) == g_lastId && pawn == g_lastSpeaker) return;
    g_lastId = At<DWORD>(entry, ENTRY_Id);
    g_lastSpeaker = pawn;

    bool over = (At<DWORD>(entry, ENTRY_State) & 4) != 0;
    Log("Radio speaker %p died %s (entry %lu); receiver %p", pawn, over ? "as his line ended" : "mid-line",
        At<DWORD>(entry, ENTRY_Id), receiver);
    if (g_cfg.stopGhost) {
        // Vanilla's own "stop the relay": stops the receiver's copy, ends both radio animations,
        // clears +0x130..+0x140. Vanilla stops the speaker's copy right after.
        reinterpret_cast<RadioStopFn>(FN_RadioStop)(mgr, nullptr, entry);
        Log("  radio voice stopped");
    }
    if (g_cfg.suspicion && !over) SendRadioCut(mgr, pawn, receiver);
}

int __fastcall Hook_BarkUpdate(BYTE* mgr, void*, BYTE* entry, int arg) {
    if (mgr && entry && *reinterpret_cast<DWORD*>(mgr) == VT_AIBarkManager) {
        __try {
            OnBarkUpdate(mgr, entry);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (++g_faults <= 20) Log("Exception in radio handler (%d); this bark is left to the game", g_faults);
        }
    }
    return g_origBarkUpdate(mgr, nullptr, entry, arg);
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
bool PatchCall(DWORD at, DWORD expectedTarget, void* repl) {
    auto p = reinterpret_cast<BYTE*>(at);
    if (p[0] != 0xE8 || at + 5 + *reinterpret_cast<int*>(p + 1) != expectedTarget) return false;
    BYTE code[5] = {0xE8};
    *reinterpret_cast<int*>(code + 1) = static_cast<int>(reinterpret_cast<DWORD>(repl) - (at + 5));
    return scc::WriteCodeAtomic(at, code, sizeof(code));
}

int g_installed = 0;  // 0 not tried, 1 hooked, -1 unsupported build

bool Install() {
    if (g_installed) return g_installed > 0;
    g_installed = -1;
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return false;
    }
    if (scc::GameBuild() == scc::BUILD_UNKNOWN) {
        Log("Conviction_game.exe is not a known build (retail 1.04 or Ubisoft Connect 2015); disabled");
        return false;
    }
    InstallLevelGen();
    bool ok = true;
    for (const Sig& s : kSigs) {
        if (!CheckBytes(s.va, SigHex(s))) {
            Log("Signature mismatch at %08lX (%s)", s.va, s.what);
            ok = false;
        }
    }
    struct Slot { DWORD vt, slot, expected; };
    const Slot slots[] = {
        {VT_AIBarkManager, SLOT_RadioStop, FN_RadioStop},
        {VT_AIBarkManager, SLOT_RadioEnd, FN_RadioEnd},
    };
    for (const Slot& s : slots) {
        DWORD cur = *reinterpret_cast<DWORD*>(s.vt + s.slot);
        if (cur != s.expected) {
            Log("vtable %08lX+%lX holds %08lX, expected %08lX", s.vt, s.slot, cur, s.expected);
            ok = false;
        }
    }
    if (!ok) return false;
    scc::PatchLock lock;
    if (!PatchCall(CALL_DivBuild, FN_DivBuild, reinterpret_cast<void*>(&Hook_DivBuild))) return false;
    if (!PatchCall(CALL_BarkUpdate, FN_BarkUpdate, reinterpret_cast<void*>(&Hook_BarkUpdate))) {
        PatchCall(CALL_DivBuild, reinterpret_cast<DWORD>(&Hook_DivBuild), reinterpret_cast<void*>(FN_DivBuild));
        return false;
    }
    g_installed = 1;
    return true;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);

    if (!IsGameProcess()) return TRUE;

    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (g_cfg.log) {
        g_log = OpenLog(g_dir, "ConvictionRadioGhost");
    }
    Log("ConvictionRadioGhost loaded (game build: %s): StopGhostRadio=%d Suspicion=%d SuspicionReaction=0x%02X",
        scc::BuildName(scc::GameBuild()), g_cfg.stopGhost, g_cfg.suspicion, g_cfg.reaction);
    if (!g_cfg.stopGhost && !g_cfg.suspicion) return TRUE;
    if (Install())
        Log("Hooks installed");
    else
        Log("Unsupported game build; nothing was changed");
    return TRUE;
}

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread, outside a running co-op match. Returns 1.
// The current level's reaction table is put back and patched again with the new settings. Log is
// start-up only.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;  // not loaded into the game
    bool log = g_cfg.log;
    LoadConfig();
    g_cfg.log = log;
    Log("Settings reloaded (Conviction.Sync): StopGhostRadio=%d Suspicion=%d SuspicionReaction=0x%02X",
        g_cfg.stopGhost, g_cfg.suspicion, g_cfg.reaction);
    if (g_cfg.stopGhost || g_cfg.suspicion) {
        bool first = !g_installed;
        if (Install()) {
            if (first) Log("Hooks installed");
        } else if (first) {
            Log("Unsupported game build; nothing was changed");
        }
    }
    if (g_installed <= 0) return 1;
    __try {
        RestoreDiversion();
        // Hooked after this level's table was built (the mod was off at start-up): adopt it.
        if (BYTE* aim = reinterpret_cast<AIManagerFn>(FN_AIManager)()) {
            int count = 0;
            if (DivTable(aim, &count) != g_divTable) OnTableBuilt(aim);
            else PatchDiversion();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_divTable = nullptr;
        Log("Re-patching the diversion table faulted");
    }
    return 1;
}
