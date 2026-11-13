// ConvictionRadioGhost - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe 1.04).
//
// 1. No ghost radio voices. When a guard speaks a radio bark ("Command, checking it out", "Moving to
//    your position", ...), the game plays the line twice: on the speaker, and on the radio of a second
//    guard (the receiver). If the speaker dies mid-line, vanilla stops only the speaker's copy, so the line
//    keeps playing from the receiver's radio: a dead man talking. This mod stops the receiver's copy too.
// 2. A cut-off radio call is suspicious. When that happens, the receiver gets the game's own
//    AI_INTERRUPTED_RADIO_CALL event (the one vanilla sends when a guard dies mid "contact!" call), and
//    that event's reaction is upgraded from a startle to a real investigation, copied from another
//    event's reaction (default: AI_HEAR_NPC_HURT).
//
// How the game works (see notes\radio-barks.md for the full write-up):
//   UEAIBarkManager (vtable 0x1063F54) = [EchelonLevelInfo + 0x46C]. Radio relay state:
//     +0x130 speaker pawn, +0x134 receiver pawn, +0x13C bark entry id, +0x140 USound*,
//     +0x158 bit0 "HQ" bark (only the receiver speaks), +0x28 -> +0x3C -> +0x48 audio subsystem.
//   Active bark entry: +0x00 id, +0x0C pawn, +0x10 USound*.
//   Bark tick 0x6C2D10 calls 0x6C15A3(entry) for each bark (the call at 0x6C2DA4 is hooked). When the
//   speaker is dead, 0x6C15A3 stops the sound on the speaker and calls vfunc +0xE4 (end radio, which
//   clears the relay), but never vfunc +0xE8 (0x6BFF7E), which also stops the receiver's copy.
//   Audio (UDareAudioSubsystem): vfunc +0x90 IsPlaying(actor, sound) = count, +0x74 StopSound(actor,
//   sound, 0, 0.0f) stops the first matching instance only.
//   AI event (0x3C bytes): +0x00 type, +0x08 location, +0x14 instigator (player pawn), +0x18 source
//   controller, +0x28 flags (bit0 always, bit1 receiver not alerted). Delivered with
//   0x5121E3(controller, &event, 0, 0) like 0x60C75D does. Controller = pawn + 0xA38.
//   Diversion table (reactions): [EchelonLevelInfo + 0x5AC] (TArray, +0x5B0 count), 0x38-byte copies of
//   the aiconfig.ini m_astDiversionList rows, index = soldierClass * 256 + eventType; row +0x00 class,
//   +0x04 event type, +0x28 iPriority. Built per level by 0x586D99.
// Co-op: both PCs run the whole simulation (lockstep), so the decision to end the relay and send the AI
// event is made from simulation state only (relay entry, speaker dead), never from what the audio
// system is playing on this PC. Stopping the sounds themselves is cosmetic and stays local.
// Every address is checked against its expected bytes first; on any mismatch nothing is patched.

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
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR)
// ---------------------------------------------------------------------------------------------
constexpr DWORD CALL_BarkUpdate = 0x006C2DA4;   // call 0x6C15A3 inside the bark manager tick
constexpr DWORD FN_BarkUpdate = 0x006C15A3;     // int __thiscall(mgr, entry, int)
constexpr DWORD VT_AIBarkManager = 0x01063F54;
constexpr DWORD SLOT_RadioStop = 0xE8;          // 0x6BFF7E: stop receiver copy + end radio
constexpr DWORD FN_RadioStop = 0x006BFF7E;
constexpr DWORD SLOT_RadioEnd = 0xE4;
constexpr DWORD FN_RadioEnd = 0x006BFEF4;
constexpr DWORD FN_LevelInfo = 0x005817C7;      // EchelonLevelInfo* __cdecl()
constexpr DWORD FN_PostEvent = 0x005121E3;      // bool __thiscall(controller, event*, int, int)
constexpr DWORD FN_SendRadioCut = 0x0060C75D;   // vanilla sender of event 0xFC (signature only)
constexpr DWORD FN_DivRow = 0x00581E2F;         // diversion row lookup (signature only)
constexpr DWORD FN_DivBuild = 0x00586D99;       // diversion table builder (signature only)
constexpr DWORD FN_EventTarget = 0x007E26AC;    // event -> target actor (signature only)
constexpr DWORD VT_DareAudio = 0x00F4A494;
constexpr DWORD FN_AudioStop = 0x004755E4;
constexpr DWORD FN_AudioIsPlaying = 0x00472FFD;

constexpr DWORD MGR_Level = 0x2C;          // LevelInfo (+0x7FC game info)
constexpr DWORD MGR_Engine = 0x28;         // -> +0x3C -> +0x48 audio
constexpr DWORD MGR_Speaker = 0x130;
constexpr DWORD MGR_Receiver = 0x134;
constexpr DWORD MGR_EntryId = 0x13C;
constexpr DWORD MGR_RadioFlags = 0x158;
constexpr DWORD ENTRY_Id = 0x00;
constexpr DWORD ENTRY_Pawn = 0x0C;
constexpr DWORD ENTRY_Sound = 0x10;
constexpr DWORD ACTOR_Flags64 = 0x64;      // & 0x100000 = player pawn
constexpr DWORD ACTOR_Location = 0x94;
constexpr DWORD PAWN_Controller = 0xA38;
constexpr DWORD CTRL_Pawn = 0x5D0;
constexpr DWORD CTRL_Brain = 0x5E8;
constexpr DWORD CTRL_Alertness = 0xBE0;    // object, vfunc +0x108 != 0 = alerted
constexpr DWORD LI_GameInfo = 0x7FC;
constexpr DWORD GI_Players = 0x3C0;        // TArray of player controllers
constexpr DWORD PC_Pawn = 0x388;
constexpr DWORD ELI_BarkManager = 0x46C;
constexpr DWORD ELI_Diversions = 0x5AC;    // TArray {data, num, max}
constexpr DWORD VSLOT_IsDead = 0x2D0;
constexpr DWORD VSLOT_IsAlerted = 0x108;
constexpr DWORD VSLOT_AudioStop = 0x74;
constexpr DWORD VSLOT_AudioIsPlaying = 0x90;

constexpr int EV_InterruptedRadioCall = 0xFC;
constexpr DWORD DIV_RowSize = 0x38;
constexpr int DIV_Classes = 5;

struct Sig {
    DWORD va;
    const char* hex;
    const char* what;
};

// "??" = wildcard.
const Sig kSigs[] = {
    {CALL_BarkUpdate, "E8 FA E7 FF FF", "call BarkUpdate in the bark tick"},
    {FN_BarkUpdate, "55 8B EC 83 EC 24 53 56 8B 75 08 57", "UEAIBarkManager::UpdateBark"},
    {FN_RadioStop, "56 8B F1 8B 86 34 01 00 00 85 C0 57", "UEAIBarkManager::StopRadio (+0x134 receiver)"},
    {FN_RadioEnd, "56 8B F1 8B 8E 30 01 00 00 57 33 FF", "UEAIBarkManager::EndRadio (+0x130 speaker)"},
    {FN_LevelInfo, "E8 69 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3", "GetEchelonLevelInfo"},
    {FN_PostEvent, "55 8B EC 8B 89 E8 05 00 00 83 EC 10", "AIController::PostEvent (+0x5E8 brain)"},
    {FN_AudioStop, "55 8B EC 51 53 56 57 8B F1 33", "UDareAudioSubsystem::StopSound"},
    {FN_AudioIsPlaying, "55 8B EC 51 8B 91 DC 00 00 00", "UDareAudioSubsystem::IsPlaying"},
    // Field offsets, confirmed by the instructions that use them:
    {0x006BFF48, "8B 4C 24 0C 8B 09 8D 86 3C 01 00 00 3B 08 75 21 83 A6 58 01 00 00 FC", "mgr+0x13C entry id, +0x158 flags"},
    {0x006C15D7, "F6 46 1C 04 8B 5E 0C 89 45 FC 75 68 F6 46 24 02 74 62 85 DB 8B 4E 10", "entry+0xC pawn, +0x10 sound"},
    {0x006C164B, "85 DB 74 29 8B 03 8B CB FF 90 D0 02 00 00", "pawn vfunc +0x2D0 is dead"},
    {0x006C1692, "8B 47 28 D9 EE 8B 40 3C 8B 48 48", "mgr+0x28 -> +0x3C -> +0x48 audio"},
    {0x006C1DFB, "8B 47 2C 8B 80 FC 07 00 00 33 DB 39 98 C4 03 00 00", "mgr+0x2C -> +0x7FC -> +0x3C4 players"},
    {0x006C1E11, "8B 80 C0 03 00 00 8B 4D 08 8B 04 88 8B 88 88 03 00 00", "players +0x3C0, pawn +0x388"},
    {0x0060C78B, "C7 45 98 FC 00 00 00 8B B0 D0 05 00 00 81 C6 94 00 00 00", "event 0xFC, ctrl+0x5D0 pawn, +0x94 location"},
    {0x0060CA3B, "8B 45 FC 8B 88 E0 0B 00 00 8B 01 FF 90 08 01 00 00 85 C0", "ctrl+0xBE0 vfunc +0x108 alerted"},
    {0x00638638, "8B 89 38 0A 00 00", "pawn+0xA38 controller"},
    {FN_EventTarget, "8B 41 14 85 C0 74 09 F7 40 64 00 00 10 00", "event+0x14 player instigator"},
    {FN_DivRow, "0F B6 81 CC 05 00 00 C1 E0 08 03 44 24 04 6B C0 38 03 81 AC 05 00 00 C2 04 00", "diversion row = class*256+type, 0x38, +0x5AC"},
    {FN_DivBuild, "55 8B EC 83 EC 10 53 56 57 8B F1 8D BE AC 05 00", "diversion table builder"},
};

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
using RadioStopFn = void(__fastcall*)(BYTE* mgr, void*, BYTE* entry);
using LevelInfoFn = BYTE*(__cdecl*)();
using PostEventFn = bool(__fastcall*)(BYTE* ctrl, void*, BYTE* ev, int, int);
using IsDeadFn = int(__fastcall*)(BYTE* pawn, void*);
using IsAlertedFn = int(__fastcall*)(BYTE* obj, void*);
using AudioStopFn = int(__fastcall*)(BYTE* audio, void*, BYTE* actor, void* sound, int, float);
using AudioIsPlayingFn = int(__fastcall*)(BYTE* audio, void*, BYTE* actor, void* sound);

const auto g_origBarkUpdate = reinterpret_cast<BarkUpdateFn>(FN_BarkUpdate);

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

BYTE* Audio(BYTE* mgr) {
    BYTE* a = At<BYTE*>(mgr, MGR_Engine);
    if (!a) return nullptr;
    a = At<BYTE*>(a, 0x3C);
    if (!a) return nullptr;
    a = At<BYTE*>(a, 0x48);
    if (!a) return nullptr;
    DWORD* vt = *reinterpret_cast<DWORD**>(a);
    if (vt[VSLOT_AudioStop / 4] != FN_AudioStop || vt[VSLOT_AudioIsPlaying / 4] != FN_AudioIsPlaying) return nullptr;
    return a;
}

int IsPlaying(BYTE* audio, BYTE* actor, void* sound) {
    return reinterpret_cast<AudioIsPlayingFn>(FN_AudioIsPlaying)(audio, nullptr, actor, sound);
}

void StopAll(BYTE* audio, BYTE* actor, void* sound) {
    for (int i = 0; i < 8 && IsPlaying(audio, actor, sound) > 0; ++i)
        reinterpret_cast<AudioStopFn>(FN_AudioStop)(audio, nullptr, actor, sound, 0, 0.0f);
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

// Give AI_INTERRUPTED_RADIO_CALL the reaction of event g_cfg.reaction (investigate instead of a startle).
// The row keeps its own soldier class, event type, priority and its huge range (1e10, so the receiver
// reacts wherever he is). Idempotent; the table is rebuilt by the game on every level load.
BYTE* g_patchedTable = nullptr;

// The rows as the game built them and as this plugin wrote them, for the table g_rowTable, so
// SuspicionReaction=0 or Suspicion=0 after a reload can put them back.
BYTE* g_rowTable = nullptr;
bool g_rowSaved[DIV_Classes];
BYTE g_origRows[DIV_Classes][DIV_RowSize];
BYTE g_newRows[DIV_Classes][DIV_RowSize];

void PatchDiversion(BYTE* eli) {
    if (!g_cfg.reaction) return;
    BYTE* tbl = At<BYTE*>(eli, ELI_Diversions);
    int count = At<int>(eli, ELI_Diversions + 4);
    if (!tbl || count < 256) return;
    if (tbl != g_rowTable) {  // a new level's table
        g_rowTable = tbl;
        memset(g_rowSaved, 0, sizeof(g_rowSaved));
    }
    int done = 0;
    for (int c = 0; c < DIV_Classes && (c + 1) * 256 <= count; ++c) {
        BYTE* dst = tbl + (c * 256 + EV_InterruptedRadioCall) * DIV_RowSize;
        BYTE* src = tbl + (c * 256 + g_cfg.reaction) * DIV_RowSize;
        // Rows that were never filled from the INI hold event type 0; leave those alone.
        if (dst[4] != EV_InterruptedRadioCall || src[4] != g_cfg.reaction) continue;
        BYTE row[DIV_RowSize];
        memcpy(row, src, DIV_RowSize);
        row[0] = dst[0];
        row[4] = dst[4];
        memcpy(row + 0x28, dst + 0x28, 4);  // iPriority
        for (DWORD o = 0x0C; o < DIV_RowSize; o += 4) {
            if (o == 0x28) continue;
            float v;
            memcpy(&v, dst + o, 4);
            if (v >= 1e9f) memcpy(row + o, dst + o, 4);  // fRange (1e10, possibly stored squared)
        }
        if (!g_rowSaved[c]) {
            memcpy(g_origRows[c], dst, DIV_RowSize);
            g_rowSaved[c] = true;
        }
        memcpy(dst, row, DIV_RowSize);
        memcpy(g_newRows[c], row, DIV_RowSize);
        ++done;
    }
    if (tbl != g_patchedTable) {
        g_patchedTable = tbl;
        Log("Diversion table %p: AI_INTERRUPTED_RADIO_CALL now reacts like event 0x%02X (%d class rows)", tbl,
            g_cfg.reaction, done);
    }
}

// Puts back the rows PatchDiversion changed in the current level's table (only rows that still hold
// what it wrote).
void RestoreDiversion() {
    BYTE* eli = reinterpret_cast<LevelInfoFn>(FN_LevelInfo)();
    if (!eli || !g_rowTable) return;
    BYTE* tbl = At<BYTE*>(eli, ELI_Diversions);
    int count = At<int>(eli, ELI_Diversions + 4);
    if (tbl != g_rowTable || count < 256) return;
    int done = 0;
    for (int c = 0; c < DIV_Classes && (c + 1) * 256 <= count; ++c) {
        BYTE* dst = tbl + (c * 256 + EV_InterruptedRadioCall) * DIV_RowSize;
        if (!g_rowSaved[c] || memcmp(dst, g_newRows[c], DIV_RowSize)) continue;
        memcpy(dst, g_origRows[c], DIV_RowSize);
        ++done;
    }
    g_rowTable = nullptr;
    if (done) Log("Diversion table %p: AI_INTERRUPTED_RADIO_CALL reaction restored (%d class rows)", tbl, done);
}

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
    BYTE* eli = reinterpret_cast<LevelInfoFn>(FN_LevelInfo)();
    if (!eli || At<BYTE*>(eli, ELI_BarkManager) != mgr) return;
    PatchDiversion(eli);

    BYTE ev[0x3C] = {};
    At<int>(ev, 0x00) = EV_InterruptedRadioCall;
    memcpy(ev + 0x08, speaker + ACTOR_Location, 12);
    At<BYTE*>(ev, 0x14) = player;
    At<BYTE*>(ev, 0x18) = ControllerOf(speaker);
    BYTE* alert = At<BYTE*>(ctrl, CTRL_Alertness);
    bool alerted = VCall<IsAlertedFn>(alert, VSLOT_IsAlerted)(alert, nullptr) != 0;
    At<DWORD>(ev, 0x28) = 1 | (alerted ? 0 : 2);
    bool ok = reinterpret_cast<PostEventFn>(FN_PostEvent)(ctrl, nullptr, ev, 0, 0);
    Log("  AI_INTERRUPTED_RADIO_CALL -> receiver %p (controller %p, %s): %s", receiver, ctrl,
        alerted ? "alerted" : "not alerted", ok ? "sent" : "no brain");
}

// Local audio only: makes sure no extra instance of the line survives on either pawn. A fault here
// changes nothing in the simulation.
void StopSounds(BYTE* mgr, BYTE* receiver, BYTE* speaker, void* sound) {
    __try {
        if (BYTE* audio = Audio(mgr)) {
            StopAll(audio, receiver, sound);
            StopAll(audio, speaker, sound);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

int g_faults = 0;  // logged, never latched: a per-PC "off" switch would split a co-op session

// Runs before vanilla's per-bark update. The speaker of the current radio relay died while the relay
// still holds his line (vanilla is about to end it without stopping the receiver's copy): end the relay
// the full way, then make the receiver suspicious. Every test here reads simulation state, never the
// local audio, so both co-op PCs act on the same bark at the same tick.
void OnBarkUpdate(BYTE* mgr, BYTE* entry) {
    BYTE* pawn = At<BYTE*>(entry, ENTRY_Pawn);
    BYTE* receiver = At<BYTE*>(mgr, MGR_Receiver);
    void* sound = At<void*>(entry, ENTRY_Sound);
    if (!pawn || !receiver || receiver == pawn || !sound) return;
    if (At<DWORD>(mgr, MGR_EntryId) != At<DWORD>(entry, ENTRY_Id)) return;  // not the relayed line
    if (At<DWORD>(mgr, MGR_RadioFlags) & 1) return;                          // HQ line, no speaker
    if (!IsDead(pawn)) return;
    // Once per cut-off line (matters with StopGhostRadio=0, where the relay is left to vanilla).
    static DWORD s_lastId = 0;
    static BYTE* s_lastSpeaker = nullptr;
    if (At<DWORD>(entry, ENTRY_Id) == s_lastId && pawn == s_lastSpeaker) return;
    s_lastId = At<DWORD>(entry, ENTRY_Id);
    s_lastSpeaker = pawn;

    Log("Radio speaker %p died mid-line (entry %lu); receiver %p", pawn, At<DWORD>(entry, ENTRY_Id), receiver);
    if (g_cfg.stopGhost) {
        // Vanilla's own "stop the relay": stops the receiver's copy, ends both radio animations,
        // clears +0x130..+0x140.
        reinterpret_cast<RadioStopFn>(FN_RadioStop)(mgr, nullptr, entry);
        StopSounds(mgr, receiver, pawn, sound);
        Log("  radio voice stopped");
    }
    if (g_cfg.suspicion) SendRadioCut(mgr, pawn, receiver);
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

bool PatchCall(DWORD at, DWORD expectedTarget, void* repl) {
    auto p = reinterpret_cast<BYTE*>(at);
    if (p[0] != 0xE8 || at + 5 + *reinterpret_cast<int*>(p + 1) != expectedTarget) return false;
    DWORD old;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<int*>(p + 1) = static_cast<int>(reinterpret_cast<DWORD>(repl) - (at + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}

int g_installed = 0;  // 0 not tried, 1 hooked, -1 unsupported build

bool Install() {
    if (g_installed) return g_installed > 0;
    g_installed = -1;
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return false;
    }
    bool ok = true;
    for (const Sig& s : kSigs) {
        if (!CheckBytes(s.va, s.hex)) {
            Log("Signature mismatch at %08lX (%s)", s.va, s.what);
            ok = false;
        }
    }
    struct Slot { DWORD vt, slot, expected; };
    const Slot slots[] = {
        {VT_AIBarkManager, SLOT_RadioStop, FN_RadioStop},
        {VT_AIBarkManager, SLOT_RadioEnd, FN_RadioEnd},
        {VT_DareAudio, VSLOT_AudioStop, FN_AudioStop},
        {VT_DareAudio, VSLOT_AudioIsPlaying, FN_AudioIsPlaying},
    };
    for (const Slot& s : slots) {
        DWORD cur = *reinterpret_cast<DWORD*>(s.vt + s.slot);
        if (cur != s.expected) {
            Log("vtable %08lX+%lX holds %08lX, expected %08lX", s.vt, s.slot, cur, s.expected);
            ok = false;
        }
    }
    if (!ok) return false;
    if (!PatchCall(CALL_BarkUpdate, FN_BarkUpdate, reinterpret_cast<void*>(&Hook_BarkUpdate))) return false;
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
    Log("ConvictionRadioGhost loaded: StopGhostRadio=%d Suspicion=%d SuspicionReaction=0x%02X", g_cfg.stopGhost,
        g_cfg.suspicion, g_cfg.reaction);
    if (!g_cfg.stopGhost && !g_cfg.suspicion) return TRUE;
    if (Install())
        Log("Hook installed");
    else
        Log("Unsupported game build; nothing was changed");
    return TRUE;
}

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread, outside a running co-op match. Returns 1.
// A new SuspicionReaction reaches the diversion table the next time a radio call is cut off (and the
// game rebuilds the table on every level load); SuspicionReaction=0 or Suspicion=0 puts the original
// rows back now. Log is start-up only.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;  // not loaded into the game
    bool log = g_cfg.log;
    LoadConfig();
    g_cfg.log = log;
    g_patchedTable = nullptr;  // log the diversion patch again
    Log("Settings reloaded (Conviction.Sync): StopGhostRadio=%d Suspicion=%d SuspicionReaction=0x%02X",
        g_cfg.stopGhost, g_cfg.suspicion, g_cfg.reaction);
    if (g_installed > 0 && (!g_cfg.suspicion || !g_cfg.reaction)) {
        __try {
            RestoreDiversion();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_rowTable = nullptr;
            Log("Restoring the diversion table faulted");
        }
    }
    if (!g_cfg.stopGhost && !g_cfg.suspicion) return 1;
    bool first = !g_installed;
    if (Install()) {
        if (first) Log("Hook installed");
    } else if (first) {
        Log("Unsupported game build; nothing was changed");
    }
    return 1;
}
