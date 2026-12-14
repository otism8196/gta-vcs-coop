// SCM bytecode assembler for the co-op's one-shot scripts (the same encoding the trainer and tools/rig.py use;
// game-internals.md 11c). Runs them on the game's own VM through vcs::rig::startCodeScript (debug/rig.h), so what
// they do is what the game's scripts would do. Kept free of game headers: tests build it without the game.
//
// Opcode numbers: every one below was verified in the running game by the trainer (docs/TRAINER.md,
// game-internals.md 11e) or the mission script fixes (11h), except the three cutscene commands, whose numbers are
// looked up at run time by scanning the game's opcode handler table (coop_addrs.h, coop_runtime.cpp) - the game
// itself is the authority for those, not a constant here.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace vcs::coop
{
    // VCS opcode numbers (verified: docs/TRAINER.md, game-internals.md 11e / 11h).
    enum : uint16_t
    {
        kOpTerminate = 0x0023,           // TERMINATE_THIS_SCRIPT
        kOpSetCharCoordinates = 0x0044,   // SET_CHAR_COORDINATES (z -100: the ground)
        kOpCreateChar = 0x003E,           // CREATE_CHAR (11h: handler 0x004120D8)
        kOpCreateCar = 0x0048,            // CREATE_CAR (12: handler 0x3D03B0)
        kOpSetCarCoordinates = 0x004E,    // SET_CAR_COORDINATES
        kOpClearWantedLevel = 0x009B,     // CLEAR_WANTED_LEVEL
        kOpGetCharHeading = 0x00CE,       // GET_CHAR_HEADING
        kOpSetCarHeading = 0x00D1,        // SET_CAR_HEADING
        kOpSetCharHealth = 0x014B,        // SET_CHAR_HEALTH
        kOpSetCarHealth = 0x014C,         // SET_CAR_HEALTH
        kOpRequestModel = 0x0160,         // REQUEST_MODEL (never LOAD_ALL_MODELS_NOW: it can hang, 11e)
        kOpMarkModelUnneeded = 0x0162,    // MARK_MODEL_AS_NO_LONGER_NEEDED
        kOpRestoreCameraJumpcut = 0x01CF, // RESTORE_CAMERA_JUMPCUT (the camera back on the player, 12)
        kOpDoFade = 0x00C9,             // DO_FADE (ms, 1 in / 0 out): the intro's fade, undone for the guest (rig.py)
        kOpWarpCharFromCarToCoord = 0x0216,
        kOpWarpCharIntoCar = 0x021C,
        kOpSetCarStatus = 0x0236,         // SET_CAR_STATUS (11h: 3 = parked)
        kOpLoadScene = 0x0253,            // LOAD_SCENE
        kOpFreezeCarPosition = 0x0325,    // FREEZE_CAR_POSITION (11h)
        kOpSetAreaVisible = 0x02EA,       // SET_AREA_VISIBLE
        kOpMarkCarUnneeded = 0x0113,      // MARK_CAR_AS_NO_LONGER_NEEDED
        // Update 8, from the Sanny Builder Library's VCS list (the same source 11e used, numbers below verified
        // against it; each is a plain command, none a condition):
        kOpSetCharRunning = 0x01EC,       // SET_CHAR_RUNNING (char, bool): the "running" flag anims are picked by
        kOpSetAnimGroupForChar = 0x015F,  // SET_ANIM_GROUP_FOR_CHAR (char, group): which walk / run / idle set it plays
        kOpGetAnimGroupFromChar = 0x042B, // GET_ANIM_GROUP_FROM_CHAR (char) -> group: read off the local player
        kOpWarpCharIntoCarAsPassenger = 0x0298, // WARP_CHAR_INTO_CAR_AS_PASSENGER (char, car, seat)
        kOpClearAllCharAnims = 0x0352,    // CLEAR_ALL_CHAR_ANIMS (char)
        // Update 9 (the Sanny VCS list, GTAMods VCSSCM.INI): objectives, so the game's own AI animates a ped
        kOpSetCharObjNoObj = 0x00A2,          // (char)
        kOpSetCharObjLeaveCar = 0x00E8,       // (char, car)
        kOpSetCharObjEnterPassenger = 0x00E9, // (char, car)
        kOpSetCharObjEnterDriver = 0x00EA,    // (char, car)
        kOpCharWalkTo = 0x00EE,               // (char, x, y)
        kOpCharRunTo = 0x0158,                // (char, x, y)
        kOpReleaseWeather = 0x010A,
        kOpClearCharThreatSearch = 0x0127,    // (char)
        kOpLockCarDoors = 0x013A,             // (car, mode: 1 unlocked, 2 locked)
        kOpSetCharHeedThreats = 0x01A4,       // (char, bool)
        kOpClearExtraColours = 0x0314,        // (fade)
        // Update 15 (same list)
        kOpSetCutsceneOffset = 0x015E,        // (x, y, z)
        kOpSetCharProofs = 0x01B1,            // (char, bullet, fire, explosion, collision, melee)
        kOpSetCarProofs = 0x01B2,             // (car, bullet, fire, explosion, collision, melee)
        kOpSetVisibilityClosest = 0x0217,     // (x, y, z, radius, model, visible)
        kOpSwapNearestBuilding = 0x0244,      // (x, y, z, radius, from, to)
        kOpFreezeCharPosition = 0x02F8,       // (char, bool)
        kOpRequestCollision = 0x0303,         // (x, y)
        kOpSprintToCoord = 0x00F5,            // (char, x, y)
        kOpGetCameraCoords = 0x0470,          // (-> x, y, z)
        // Update 13: the trainer's weapon commands (vcs_trainer.cpp, verified in game: docs/TRAINER.md)
        kOpGiveWeaponToChar = 0x0106,         // (char, type, ammo): loads nothing - the model must already be resident
        kOpSetCurrentCharWeapon = 0x010B,     // (char, type): the gun in hand (0: the fists)
        kOpRemoveAllCharWeapons = 0x02D4,     // (char)
        // Update 17, from the Sanny Builder Library's vcs.json (library/vcs/vcs.json on GitHub, checked beside the
        // objectives already in use: 00E8 / 00E9 / 00EA / 00EE agree)
        kOpSetCharObjKillCharOnFoot = 0x00E4,   // (char, target): the game's own AI fights / shoots, with its animations
        kOpSetCharObjKillCharAnyMeans = 0x00E5, // (char, target)
        kOpSetCharObjAimGunAtChar = 0x00F4,     // (char, target)
        // the building-swap system (how this game switches interiors and scenery on), vcs.json:
        kOpStoreBuildingSwap = 0x03C7,          // (int x4)
        kOpSwapBuildings = 0x03DA,              // (int, int)
        kOpStreamBuildingSwaps = 0x03DB,        // ()
        kOpToggleBuildingSwapState = 0x0482,    // (int, int)
        kOpSwitchStreaming = 0x0241,            // (bool)
    };

    // The cutscene commands, found at run time from the game's handler table (coop_runtime.cpp "cutscene opcodes"):
    // LOAD_CUTSCENE writes manager state 1 (0x427120, in FUN_00426220), START = FUN_00428170, CLEAR writes 0 and
    // restores the traffic (FUN_00427820). 0 = not found: cutscene sync stays off.
    struct CutsceneOpcodes
    {
        uint16_t load = 0;
        uint16_t start = 0;
        uint16_t clear = 0;
        bool found() const { return load && start && clear; }
    };

    // One script's bytecode. Arguments carry a type byte (11c); the player is global 0x2A5 (11a: one handle for the
    // player and the player's char).
    class Scm
    {
    public:
        Scm &op(uint16_t code)
        {
            put(code & 0xFF);
            return put(code >> 8);
        }
        Scm &i(int32_t v)
        {
            if (v == 0)
                return put(0x01);
            if (v >= -128 && v < 128)
                return put(0x07).put(static_cast<uint8_t>(v));
            if (v >= -32768 && v < 32768)
                return put(0x08).put(v & 0xFF).put((v >> 8) & 0xFF);
            put(0x06);
            for (int k = 0; k < 4; ++k)
                put((static_cast<uint32_t>(v) >> (8 * k)) & 0xFF);
            return *this;
        }
        Scm &f(float v)
        {
            uint32_t bits;
            std::memcpy(&bits, &v, 4);
            put(0x09);
            for (int k = 0; k < 4; ++k)
                put((bits >> (8 * k)) & 0xFF);
            return *this;
        }
        Scm &b(bool v) { return i(v ? 1 : 0); }
        Scm &player() { return put(0xCF).put(0xA5); } // global 0x2A5: the player
        Scm &local(int n) { return put(static_cast<uint8_t>(0x0D + n)); }
        // A string argument (type 10, NUL-terminated inline): a cutscene's name.
        Scm &str(const char *s)
        {
            put(0x0A);
            for (const char *p = s; *p; ++p)
                put(static_cast<uint8_t>(*p));
            return put(0);
        }
        bool empty() const { return m_code.empty(); }
        size_t size() const { return m_code.size() + 2; }
        std::vector<uint8_t> finished() const
        {
            std::vector<uint8_t> out = m_code;
            out.push_back(kOpTerminate & 0xFF);
            out.push_back(kOpTerminate >> 8);
            return out;
        }

    private:
        Scm &put(uint32_t byte)
        {
            m_code.push_back(static_cast<uint8_t>(byte));
            return *this;
        }
        std::vector<uint8_t> m_code;
    };
}
