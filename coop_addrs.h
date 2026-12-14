// Game addresses the co-op reads and writes (every one from docs/game-internals.md; the section is noted). The
// runtime works on the raw EE RAM buffer like the trainer and the rig do (rdram + address; PS2 addresses are
// direct offsets into it).
#pragma once

#include <cstdint>

namespace vcs::coop
{
    constexpr uint32_t kRamMask = 0x01FFFFFFu; // 32 MB EE RAM

    // ---- globals (game-internals.md 11b, 12, 12d) ----------------------------------------------------------------
    constexpr uint32_t kPlayerPed = 0x004E4910u;       // CWorld::Players[0].m_pPed (0 until the game creates it)
    constexpr uint32_t kPedPoolPtr = 0x00487A94u;      // -> CPool {u32 entries, u32 flags, u32 size}, entries 0xD20
    constexpr uint32_t kVehiclePoolPtr = 0x00487A98u;  // entries 0x8C0
    constexpr uint32_t kScriptSpacePtr = 0x0048741Cu;  // 0 until the script engine runs
    constexpr uint32_t kActiveScripts = 0x004CD3C4u;   // active CRunningScript list head (+0 next, +0x10 IP)
    constexpr uint32_t kGameTimeMs = 0x004CD104u;      // CTimer's ms: stands still while paused / loading
    constexpr uint32_t kClockHours = 0x004CD148u;      // hours, minutes (bytes)
    constexpr uint32_t kCutsceneMgrPtr = 0x0048F820u;  // -> the cutscene manager; +0x34: 0 none, 1 loading, 2 loaded
    constexpr uint32_t kCarDensity = 0x0048A968u;      // float, the spawners' multiplier (12d)
    constexpr uint32_t kPedDensity = 0x00487FF8u;      // float
    constexpr uint32_t kPedCapOutdoors = 0x00488004u;  // 25: the ped spawner's cap (12d)
    constexpr uint32_t kPedCapInside = 0x00488008u;    // 30
    constexpr uint32_t kPad0 = 0x005147A8u;            // CPad 0; +0x96 s16 DisablePlayerControls (12a)
    constexpr uint32_t kUserPause = 0x004CD2ACu;       // CTimer::m_UserPause (game-internals 4): the pause menu's pause;
                                                       // the co-op clears it - the world runs while the menu is up
    constexpr uint32_t kWantedGlobal = 0x004CD118u;    // the wanted level 0..6 (game-internals 716: set from the player's zone)
    constexpr uint32_t kStreaming = 0x00489FF8u;       // -> CStreaming; +200 -> per-model info (0x18, +0xC: 1 loaded)
    constexpr uint32_t kOpcodeTable = 0x004BEAF0u;     // 1381 entries of 8: {s16, u16 valid, u32 handler} (11b)
    constexpr uint32_t kOpcodeCount = 1381;
    constexpr uint32_t kModelInfos = 0x00486518u;      // -> CModelInfo::ms_modelInfoPtrs (12)
    constexpr uint32_t kTextTable = 0x0048A2A0u;       // -> -> {entries, count, ...} (12: names)
    constexpr uint32_t kCamera = 0x006F44D0u;          // TheCamera; +0x50 the active CCam index byte, +0x70 the CCams
    constexpr uint32_t kCameraCcamSize = 0x270u;       // (game_info.cpp: cam = +0x70 + (byte +0x50 % 3) * 0x270)
    constexpr uint32_t kCamFront = 0x10u;              // the CCam's Front vector: where it looks

    // ---- entity layout (game-internals.md 12) --------------------------------------------------------------------
    constexpr uint32_t kEntMatrixRight = 0x00u;   // 3 floats + a spare word, then
    constexpr uint32_t kEntMatrixForward = 0x10u; // ... : heading = atan2(-fx, fy) in degrees
    constexpr uint32_t kEntMatrixUp = 0x20u;
    constexpr uint32_t kEntMatrixPos = 0x30u;
    constexpr uint32_t kEntModel = 0x56u;         // u16 model index
    constexpr uint32_t kEntFlags = 0x48u;         // 64-bit; bit 32 = bRemoveFromWorld
    constexpr uint32_t kPedFlags = 0x1C8u;        // 64-bit; bit 63 = bFadeOut (fades the ped out and destroys it)
    constexpr uint32_t kPedHealth = 0x4E4u;       // float, 100 full
    constexpr uint32_t kPedVehicle = 0x480u;      // the vehicle it is in, 0 on foot
    constexpr uint32_t kPedWeapons = 0x578u;      // 10 slots of 0x1C: type, state (1 firing), clip, total
    constexpr uint32_t kPedWeaponSlot = 0x789u;    // s8: the slot in hand right now (0 the fists: game-internals 12c)
    constexpr uint32_t kPedStatePrev = 0x8A4u;    // the other copy of the ped state (game-internals.md 12)
    constexpr uint32_t kPedState = 0x8C4u;        // 1 on foot, 0x37 driving, 0x39 / 0x3A dying / dead
    constexpr uint32_t kCarHealth = 0x278u;       // float, 1000 new

    // ---- the cutscene command handlers, for the run-time opcode lookup (game-internals.md 5a, 6m) ----------------
    // CPhysical's move speed (x, y, z; game-internals.md 12: units per 1/50 s, so x 50 = m/s) and CGame::currArea
    // (0 outdoors, 2 the Fort Baxter barracks ...: one global for the whole world, set by SET_AREA_VISIBLE)
    constexpr uint32_t kEntMoveSpeed = 0x140u;
    constexpr uint32_t kCurrArea = 0x00489F7Cu;
    // CWeather (game-internals.md: "CWeather::Update FUN_003E3720", the rain notes)
    // CVehicle's occupants (game-internals.md: "the vehicle has a driver (+0x384)"; the passenger pointers follow
    // it, as in VC - the range is searched, so their exact count does not matter)
    constexpr uint32_t kCarDriver = 0x384u;
    constexpr uint32_t kCarPassengers = 0x388u;
    constexpr uint32_t kCarPassengerSlots = 8u;
    constexpr uint32_t kWeatherOld = 0x004CD29Eu;    // s16
    constexpr uint32_t kWeatherNew = 0x004CD2A0u;    // s16
    constexpr uint32_t kWeatherInterp = 0x004CD2F0u; // float 0..1
    constexpr uint32_t kFnCutsceneLoad = 0x00426220u;  // contains 0x427120 (manager state -> 1)
    constexpr uint32_t kFnCutsceneStart = 0x00428170u; // StartCutscene (named, 5a)
    constexpr uint32_t kFnCutsceneClear = 0x00427820u; // contains 0x427a8c (state -> 0), restores traffic

    // ---- script slots (game-internals.md 11b) ---------------------------------------------------------------------
    constexpr uint32_t kScriptSize = 0x218u;
    constexpr uint32_t kScriptIp = 0x10u;
    constexpr uint32_t kScriptWake = 0x200u;     // u32 game ms: the script sleeps until then
    constexpr uint32_t kScriptActive = 0x208u;   // u8
    constexpr uint32_t kScriptLocals = 0x54u;    // a one-shot script's outputs (locals 0..) until its slot is reused
    constexpr uint32_t kScriptCodeOffset = 0x114u; // a rig script's code lives here (11d)
    constexpr uint32_t kScriptCodeEnd = 0x1C4u;

    constexpr uint32_t kPedPoolEntrySize = 0xD20u;
    constexpr uint32_t kVehiclePoolEntrySize = 0x8C0u;
}
