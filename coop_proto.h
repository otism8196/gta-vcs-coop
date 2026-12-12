// Co-op wire format helpers and the application-level messages (docs/COOP.md).
//
// Everything is little-endian, written byte by byte (no struct casts), so the format does not depend on the
// compiler's layout or the host's endianness. Pure data: no game, no sockets - tests/coop/coop_net_test.cpp
// covers it without the game.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace vcs::coop
{
    class Writer
    {
    public:
        explicit Writer(std::vector<uint8_t> &out) : m_out(out) {}
        void u8(uint8_t v) { m_out.push_back(v); }
        void u16(uint16_t v)
        {
            u8(static_cast<uint8_t>(v));
            u8(static_cast<uint8_t>(v >> 8));
        }
        void u32(uint32_t v)
        {
            u16(static_cast<uint16_t>(v));
            u16(static_cast<uint16_t>(v >> 16));
        }
        void i16(int16_t v) { u16(static_cast<uint16_t>(v)); }
        void f32(float v)
        {
            uint32_t bits;
            std::memcpy(&bits, &v, sizeof bits);
            u32(bits);
        }
        // `n` bytes, the text cut or zero-padded to fit.
        void fixedString(const std::string &s, size_t n)
        {
            for (size_t i = 0; i < n; ++i)
                u8(i < s.size() ? static_cast<uint8_t>(s[i]) : 0);
        }

    private:
        std::vector<uint8_t> &m_out;
    };

    // A read past the end sets ok() false and returns zeros; check ok() once after decoding a message.
    class Reader
    {
    public:
        Reader(const uint8_t *data, size_t size) : m_p(data), m_end(data + size) {}
        bool ok() const { return m_ok; }
        size_t remaining() const { return static_cast<size_t>(m_end - m_p); }
        uint8_t u8()
        {
            if (m_p >= m_end)
            {
                m_ok = false;
                return 0;
            }
            return *m_p++;
        }
        uint16_t u16()
        {
            const uint16_t lo = u8();
            return static_cast<uint16_t>(lo | (u8() << 8));
        }
        uint32_t u32()
        {
            const uint32_t lo = u16();
            return lo | (static_cast<uint32_t>(u16()) << 16);
        }
        int16_t i16() { return static_cast<int16_t>(u16()); }
        float f32()
        {
            const uint32_t bits = u32();
            float v;
            std::memcpy(&v, &bits, sizeof v);
            return v;
        }
        std::string fixedString(size_t n)
        {
            std::string s;
            for (size_t i = 0; i < n; ++i)
            {
                const uint8_t c = u8();
                if (c != 0 && s.size() == i)
                    s.push_back(static_cast<char>(c));
            }
            return s;
        }

    private:
        const uint8_t *m_p;
        const uint8_t *m_end;
        bool m_ok = true;
    };

    // ---- Application messages: the first byte of every message handed to Session::send* -------------------------

    enum class AppMsg : uint8_t
    {
        PlayerState = 1, // unreliable, ~20 Hz, both directions: where a player is and what they do
        Snapshot = 2,    // unreliable, host -> guest: the host's nearby peds and vehicles (EntityRecord list)
        CutsceneStart = 3, // reliable, host -> guest: a cutscene began (name, and the host's clock at its start)
        CutsceneEnd = 4,   // reliable, host -> guest
        ShotEvent = 5,     // RELIABLE, guest -> host: the guest fired (where, which way, with what) - a lost shot is a miss
                           // the player never made, so shots are not left to chance (they were unreliable before)
        Resync = 6,        // reliable, host -> guest: the host's world was rebuilt (a save load, a death) - start over
        CutsceneOps = 7,  // reliable, host -> guest: the cutscene opcode numbers the host read out of its own game
        ObjectiveText = 8, // reliable, host -> guest: a mission text command the host's game ran, re-run by the guest
    };

    // The most arguments any synchronised text command takes (PRINT_WITH_6_NUMBERS: the key and eight ints).
    constexpr size_t kMaxTextArgs = 8;

    // A player: position, heading and the few things the other side needs to draw and animate it. When driving,
    // pos / heading are the vehicle's (the ped's own matrix is relative then, game-internals.md 12).
    struct PlayerState
    {
        uint32_t tick = 0; // sender's frame counter: a state older than the newest seen is dropped
        float pos[3] = {0, 0, 0};
        float heading = 0;
        uint16_t vehicleNetId = 0; // the pool handle of the vehicle the player drives, 0 on foot, 0xFFFF own local car
        uint16_t vehicleModel = 0; // its model, 0 on foot (the other side shows a car of that model)
        uint16_t pedModel = 0;     // the player's ped model (what they look like; changes with the clothes)
        uint8_t weapon = 0;        // current weapon type (game-internals.md 12: 0..39)
        uint8_t health = 100;
        uint16_t flags = 0; // bit 0 aiming, bit 1 shooting, bit 2 crouching, bit 3 sprinting, bit 4 dead,
                             // bit 5 riding as a passenger (driving is vehicleNetId without it: seat 0 rides)
        float vel[3] = {0, 0, 0}; // metres per second (the entity's move speed x 50): the other side predicts ahead with it
        uint32_t sentMs = 0; // the sender's clock (ms) when this was sent: the other side interpolates by it (coop_logic.h)
        uint8_t area = 0;    // CGame::currArea of the sender: 0 outdoors, 2 the Fort Baxter barracks ... (an interior is
                             // a different world: a guest shown at an interior's coordinates in the outdoor one is
                             // "inside a texture")
        uint8_t wantedLevel = 0; // the sender's wanted level 0..6 (game-internals.md 716: the global at 0x4CD118)
        uint16_t carHealth = 0; // the health of the vehicle the sender DRIVES (1000 new), 0 when not driving / unknown:
                                // the driver's side owns the car they drive - its dents are theirs to report (update 12)
    };

    inline void encode(std::vector<uint8_t> &out, const PlayerState &s)
    {
        Writer w(out);
        w.u8(static_cast<uint8_t>(AppMsg::PlayerState));
        w.u32(s.tick);
        for (float f : s.pos)
            w.f32(f);
        w.f32(s.heading);
        w.u16(s.vehicleNetId);
        w.u16(s.vehicleModel);
        w.u16(s.pedModel);
        w.u8(s.weapon);
        w.u8(s.health);
        w.u16(s.flags);
        for (float f : s.vel)
            w.f32(f);
        w.u32(s.sentMs);
        w.u8(s.area);
        w.u8(s.wantedLevel);
        w.u16(s.carHealth);
    }

    // `r` is positioned after the AppMsg byte.
    inline bool decode(Reader &r, PlayerState &s)
    {
        s.tick = r.u32();
        for (float &f : s.pos)
            f = r.f32();
        s.heading = r.f32();
        s.vehicleNetId = r.u16();
        s.vehicleModel = r.u16();
        s.pedModel = r.u16();
        s.weapon = r.u8();
        s.health = r.u8();
        s.flags = r.u16();
        for (float &f : s.vel)
            f = r.f32();
        s.sentMs = r.u32();
        s.area = r.u8();
        s.wantedLevel = r.u8();
        s.carHealth = r.u16();
        return r.ok();
    }

    // Velocities on the wire for the host's traffic: 1/32 m/s in a signed 16-bit (+-1023 m/s), 6 bytes instead of 12.
    inline int16_t quantizeVelocity(float metresPerSecond)
    {
        float q = metresPerSecond * 32.0f;
        if (!(q == q)) // NaN
            return 0;
        if (q > 32767.0f)
            q = 32767.0f;
        if (q < -32767.0f)
            q = -32767.0f;
        return static_cast<int16_t>(q < 0.0f ? q - 0.5f : q + 0.5f);
    }
    inline float dequantizeVelocity(int16_t q) { return static_cast<float>(q) / 32.0f; }

    // One ped or vehicle of the host's world, for Snapshot (the host owns the world: the guest only draws these).
    // netId: the host's pool handle (slot << 8 | generation, stable while the entity lives), with bit 15 set for a
    // vehicle - so a ped and a car in the same slot number are still different entities.
    struct EntityRecord
    {
        uint16_t netId = 0; 
        uint8_t kind = 0;   // 1 ped, 2 vehicle
        uint16_t model = 0; // model index (game-internals.md 12: +0x56)
        float pos[3] = {0, 0, 0};
        float heading = 0;
        uint16_t flags = 0;
        float vel[3] = {0, 0, 0}; // metres per second (quantized on the wire, see quantizeVelocity)
        uint16_t aux = 0;  // kind 1: the vehicle the ped is seated in (its raw pool handle; 0 on foot) - update 12:
                           //          the other side seats them in the car instead of a ghost car driving itself.
                           //          flags bit 0 = seated, bit 1 = at the wheel.
                           // kind 2: the vehicle's health (1000 new, 0 = leave it alone) - one dent shown on both
                           //         sides, the gates only one of them has stop counting twice.
    };

    // Bytes one EntityRecord takes on the wire (the Snapshot's budget is computed from it).
    constexpr size_t kEntityRecordBytes = 2 + 1 + 2 + 12 + 4 + 2 + 6 + 2;

    inline void encode(Writer &w, const EntityRecord &e)
    {
        w.u16(e.netId);
        w.u8(e.kind);
        w.u16(e.model);
        for (float f : e.pos)
            w.f32(f);
        w.f32(e.heading);
        w.u16(e.flags);
        for (float f : e.vel)
            w.i16(quantizeVelocity(f));
        w.u16(e.aux);
    }

    inline bool decode(Reader &r, EntityRecord &e)
    {
        e.netId = r.u16();
        e.kind = r.u8();
        e.model = r.u16();
        for (float &f : e.pos)
            f = r.f32();
        e.heading = r.f32();
        e.flags = r.u16();
        for (float &f : e.vel)
            f = dequantizeVelocity(r.i16());
        e.aux = r.u16();
        return r.ok();
    }

    struct CutsceneStart
    {
        std::string name; // the cutscene's name, up to 8 characters (the game's own, game-internals.md 11)
        uint32_t hostClockMs = 0;
    };

    inline void encode(std::vector<uint8_t> &out, const CutsceneStart &c)
    {
        Writer w(out);
        w.u8(static_cast<uint8_t>(AppMsg::CutsceneStart));
        w.fixedString(c.name, 8);
        w.u32(c.hostClockMs);
    }

    inline bool decode(Reader &r, CutsceneStart &c)
    {
        c.name = r.fixedString(8);
        c.hostClockMs = r.u32();
        return r.ok();
    }

    // The game's own cutscene command numbers (LOAD / START / CLEAR), read out of the running game by the host's
    // function hooks (the opcode the calling script is executing is in its IP). The host is the authority and tells
    // the guest, whose own story never runs a cutscene to learn them from. 0: not learned yet.
    struct CutsceneOps
    {
        uint16_t load = 0;
        uint16_t start = 0;
        uint16_t clear = 0;
    };

    inline void encode(std::vector<uint8_t> &out, const CutsceneOps &c)
    {
        Writer w(out);
        w.u8(static_cast<uint8_t>(AppMsg::CutsceneOps));
        w.u16(c.load);
        w.u16(c.start);
        w.u16(c.clear);
    }

    inline bool decode(Reader &r, CutsceneOps &c)
    {
        c.load = r.u16();
        c.start = r.u16();
        c.clear = r.u16();
        return r.ok();
    }

    // The host's world as the guest draws it: what its traffic and peds are doing, the clock the host drives, and the
    // health of the guest's own ped as the host's world deals it. Unreliable: a newer tick replaces an older one.
    struct Snapshot
    {
        uint32_t tick = 0;          // the host's frame counter
        uint32_t sentMs = 0;        // the host's clock (ms) when sent: every record is drawn by it (coop_logic.h)
        uint8_t guestHealth = 100;  // the guest's puppet ped on the host - which is the guest's own reported health
                                    // now (update 12: each side owns its health, the copy follows the report)
        uint16_t clockMinutes = 0;  // hours * 60 + minutes of the host's clock (game-internals.md 12: 0x4CD148)
        std::vector<EntityRecord> entities; // nearest first, up to the packet's budget
        bool hasWeather = false;    // update 9, appended after the records
        uint8_t weatherOld = 0, weatherNew = 0;
        uint16_t weatherInterp = 0; // 0..65535 = 0..1
    };

    inline void encode(std::vector<uint8_t> &out, const Snapshot &s)
    {
        Writer w(out);
        w.u8(static_cast<uint8_t>(AppMsg::Snapshot));
        w.u32(s.tick);
        w.u32(s.sentMs);
        w.u8(s.guestHealth);
        w.u16(s.clockMinutes);
        w.u8(static_cast<uint8_t>(s.entities.size()));
        for (const EntityRecord &e : s.entities)
            encode(w, e);
        if (s.hasWeather)
        {
            w.u8(s.weatherOld);
            w.u8(s.weatherNew);
            w.u16(s.weatherInterp);
        }
    }

    // `r` is positioned after the AppMsg byte.
    inline bool decode(Reader &r, Snapshot &s)
    {
        s.tick = r.u32();
        s.sentMs = r.u32();
        s.guestHealth = r.u8();
        s.clockMinutes = r.u16();
        const uint8_t count = r.u8();
        s.entities.clear();
        for (uint8_t i = 0; i < count && r.ok(); ++i)
        {
            EntityRecord e;
            decode(r, e);
            s.entities.push_back(e);
        }
        s.hasWeather = false;
        if (r.ok())
        {
            Reader tail = r; // optional: an older host sends nothing here
            s.weatherOld = tail.u8();
            s.weatherNew = tail.u8();
            s.weatherInterp = tail.u16();
            s.hasWeather = tail.ok();
        }
        return r.ok();
    }

    // One mission text command the host's script VM ran (PRINT / PRINT_NOW / PRINT_WITH_NUMBER / PRINT_BIG /
    // PRINT_HELP / the CLEARs: the objective line, the big mission messages, the help boxes - docs/COOP.md
    // "Mission text"). The host's function hook read the command's arguments out of the running script; the guest
    // re-runs the SAME command on its own VM, so the text comes out of its own game with the same key, numbers and
    // style. `floatMask` bit i: args[i] carries float bits (the guest re-emits those as floats).
    struct TextEvent
    {
        uint16_t opcode = 0;      // the game command's number (the wire carries the number, not the text)
        char key[9] = {0};        // the GXT key, NUL-terminated ("" when the command takes none)
        uint8_t count = 0;        // how many int / float arguments follow (kMaxTextArgs at most)
        uint8_t floatMask = 0;    // bit i set: argument i is float bits
        int32_t args[kMaxTextArgs] = {0};
    };

    inline void encode(std::vector<uint8_t> &out, const TextEvent &t)
    {
        Writer w(out);
        w.u8(static_cast<uint8_t>(AppMsg::ObjectiveText));
        w.u16(t.opcode);
        w.fixedString(std::string(t.key, strnlen(t.key, sizeof t.key)), 8);
        w.u8(t.count);
        w.u8(t.floatMask);
        for (size_t i = 0; i < t.count && i < kMaxTextArgs; ++i)
            w.u32(static_cast<uint32_t>(t.args[i]));
    }

    // `r` is positioned after the AppMsg byte.
    inline bool decode(Reader &r, TextEvent &t)
    {
        t.opcode = r.u16();
        for (size_t i = 0; i < 8; ++i)
        {
            const uint8_t c = r.u8();
            t.key[i] = static_cast<char>(c);
        }
        t.key[8] = 0;
        t.count = r.u8();
        t.floatMask = r.u8();
        if (t.count > kMaxTextArgs)
            t.count = static_cast<uint8_t>(kMaxTextArgs);
        for (size_t i = 0; i < t.count; ++i)
            t.args[i] = static_cast<int32_t>(r.u32());
        return r.ok();
    }

    // The guest fired a gun: the host runs the shot through its own world (it owns the peds and the damage).
    struct ShotEvent
    {
        uint32_t tick = 0;   // dropped when a newer shot from the same player was already applied
        float origin[3] = {0, 0, 0};
        float dir[3] = {0, 0, 0}; // normalised
        uint8_t weapon = 0;       // weapon type, for the damage
    };

    inline void encode(std::vector<uint8_t> &out, const ShotEvent &s)
    {
        Writer w(out);
        w.u8(static_cast<uint8_t>(AppMsg::ShotEvent));
        w.u32(s.tick);
        for (float f : s.origin)
            w.f32(f);
        for (float f : s.dir)
            w.f32(f);
        w.u8(s.weapon);
    }

    inline bool decode(Reader &r, ShotEvent &s)
    {
        s.tick = r.u32();
        for (float &f : s.origin)
            f = r.f32();
        for (float &f : s.dir)
            f = r.f32();
        s.weapon = r.u8();
        return r.ok();
    }
}
