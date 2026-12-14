// Co-op wire format helpers and the application-level messages (docs/COOP.md).
//
// Everything is little-endian, written byte by byte (no struct casts), so the format does not depend on the
// compiler's layout or the host's endianness. Pure data: no game, no sockets - tests/coop/coop_net_test.cpp
// covers it without the game.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cmath>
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

    // ---- a vehicle's full orientation (update 20) ------------------------------------------------------------------
    //
    // A car in the air is more than a heading: it pitches over crests, rolls into banks, flips on its roof. The old
    // protocol carried only the heading, so a car that rolled on the host stood flat on the guest - stunts looked
    // wrong on one side of the link or the other. The full orientation now travels the wire the way SA:MP carried a
    // car's rotation: as a quaternion, interpolated between the two states around the drawn moment (slerp), and
    // written into the entity's matrix as the right / forward / up rows - so what one side sees in the air, the
    // other sees exactly.
    //
    // Convention, from the game's own rows (game-internals.md 12): a heading-0 entity stores right (-1, 0, 0),
    // forward (0, 1, 0), up (0, 0, 1) - and those three obey forward x right = up, right x up = forward, up x
    // forward = right: read as the triple (forward, right, up) the basis is right-handed, so a plain rotation
    // carries it with no reflection smuggled in. quatToAxes(quatFromAxes(...)) hands the rows back to within the
    // float rounding (the logic tests check it), and a read that is not an orthonormal rotation (a matrix the game
    // left half-made) is straightened by the cross products as it is packed.
    // A quaternion is q[0]=w, q[1]=x, q[2]=y, q[3]=z; all-zero means "no full orientation" (a ped on foot, an older
    // sender's record): the heading is all there is then, as it always was.

    inline bool quatSane(const float q[4])
    {
        for (int i = 0; i < 4; ++i)
            if (!std::isfinite(q[i]))
                return false;
        const float n2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        return n2 > 0.25f && n2 < 4.0f;
    }

    inline void quatCopy(float out[4], const float in[4])
    {
        for (int i = 0; i < 4; ++i)
            out[i] = in[i];
    }

    // The entity's matrix rows -> a quaternion. The rows are straightened into an exact rotation first (forward
    // normalised, right made orthogonal to it, up as their cross), so whatever the game left in them, what comes
    // back out of quatToAxes is a proper orthonormal frame of the same shape.
    inline void quatFromAxes(const float rightIn[3], const float fwdIn[3], const float upIn[3], float q[4])
    {
        (void)upIn;
        float f[3] = {fwdIn[0], fwdIn[1], fwdIn[2]};
        float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
        if (!(fl > 0.00001f))
        {
            for (int i = 0; i < 4; ++i) // no forward row at all (all zero, NaN): no rotation, not a made-up one
                q[i] = 0.0f;
            return;
        }
        for (int i = 0; i < 3; ++i)
            f[i] /= fl;
        float r[3] = {rightIn[0], rightIn[1], rightIn[2]};
        const float fdotr = f[0] * r[0] + f[1] * r[1] + f[2] * r[2];
        for (int i = 0; i < 3; ++i)
            r[i] -= fdotr * f[i];
        float rl = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        if (!(rl > 0.00001f))
            rl = 1.0f;
        for (int i = 0; i < 3; ++i)
            r[i] /= rl;
        const float u[3] = {f[1] * r[2] - f[2] * r[1], f[2] * r[0] - f[0] * r[2], f[0] * r[1] - f[1] * r[0]};
        // Shepperd's method on the rows (forward, right, up) - the right-handed order above.
        const float m[3][3] = {{f[0], f[1], f[2]}, {r[0], r[1], r[2]}, {u[0], u[1], u[2]}};
        const float trace = m[0][0] + m[1][1] + m[2][2];
        if (trace > 0.0f)
        {
            const float s = std::sqrt(trace + 1.0f) * 2.0f;
            q[0] = 0.25f * s;
            q[1] = (m[2][1] - m[1][2]) / s;
            q[2] = (m[0][2] - m[2][0]) / s;
            q[3] = (m[1][0] - m[0][1]) / s;
        }
        else if (m[0][0] > m[1][1] && m[0][0] > m[2][2])
        {
            const float s = std::sqrt(1.0f + m[0][0] - m[1][1] - m[2][2]) * 2.0f;
            q[0] = (m[2][1] - m[1][2]) / s;
            q[1] = 0.25f * s;
            q[2] = (m[0][1] + m[1][0]) / s;
            q[3] = (m[0][2] + m[2][0]) / s;
        }
        else if (m[1][1] > m[2][2])
        {
            const float s = std::sqrt(1.0f + m[1][1] - m[0][0] - m[2][2]) * 2.0f;
            q[0] = (m[0][2] - m[2][0]) / s;
            q[1] = (m[0][1] + m[1][0]) / s;
            q[2] = 0.25f * s;
            q[3] = (m[1][2] + m[2][1]) / s;
        }
        else
        {
            const float s = std::sqrt(1.0f + m[2][2] - m[0][0] - m[1][1]) * 2.0f;
            q[0] = (m[1][0] - m[0][1]) / s;
            q[1] = (m[0][2] + m[2][0]) / s;
            q[2] = (m[1][2] + m[2][1]) / s;
            q[3] = 0.25f * s;
        }
        const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (n > 0.00001f && std::isfinite(n))
            for (int i = 0; i < 4; ++i)
                q[i] /= n;
        else
            for (int i = 0; i < 4; ++i)
                q[i] = 0.0f;
    }

    // The quaternion -> the entity's matrix rows (right / forward / up), an exact orthonormal frame.
    inline void quatToAxes(const float qIn[4], float right[3], float fwd[3], float up[3])
    {
        float q[4];
        quatCopy(q, qIn);
        const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (!(n > 0.00001f) || !std::isfinite(n))
        {
            fwd[0] = 0.0f; fwd[1] = 1.0f; fwd[2] = 0.0f;
            right[0] = -1.0f; right[1] = 0.0f; right[2] = 0.0f;
            up[0] = 0.0f; up[1] = 0.0f; up[2] = 1.0f;
            return;
        }
        for (int i = 0; i < 4; ++i)
            q[i] /= n;
        const float w = q[0], x = q[1], y = q[2], z = q[3];
        // the exact inverse of the packing above (the logic tests round-trip it): the rows (forward, right, up) of
        // the rotation the quaternion is - m01 = 2(xy - wz) and its mirrors, the convention Shepperd's read assumes
        fwd[0] = 1.0f - 2.0f * (y * y + z * z);
        fwd[1] = 2.0f * (x * y - w * z);
        fwd[2] = 2.0f * (x * z + w * y);
        right[0] = 2.0f * (x * y + w * z);
        right[1] = 1.0f - 2.0f * (x * x + z * z);
        right[2] = 2.0f * (y * z - w * x);
        up[0] = 2.0f * (x * z - w * y);
        up[1] = 2.0f * (y * z + w * x);
        up[2] = 1.0f - 2.0f * (x * x + y * y);
    }

    inline void quatSlerp(const float aIn[4], const float bIn[4], float u, float out[4])
    {
        if (!quatSane(aIn) || !quatSane(bIn))
        {
            if (quatSane(bIn))
                quatCopy(out, bIn);
            else if (quatSane(aIn))
                quatCopy(out, aIn);
            else
                for (int i = 0; i < 4; ++i)
                    out[i] = 0.0f;
            return;
        }
        float b[4];
        quatCopy(b, bIn);
        float dot = aIn[0] * b[0] + aIn[1] * b[1] + aIn[2] * b[2] + aIn[3] * b[3];
        if (dot < 0.0f) // the two sit on opposite sides of the sphere: the long way round is never the one to draw
        {
            for (int i = 0; i < 4; ++i)
                b[i] = -b[i];
            dot = -dot;
        }
        if (dot > 0.9995f) // nearly the same rotation: a straight line between, normalised
        {
            float l[4];
            for (int i = 0; i < 4; ++i)
                l[i] = aIn[i] + (b[i] - aIn[i]) * u;
            const float n = std::sqrt(l[0] * l[0] + l[1] * l[1] + l[2] * l[2] + l[3] * l[3]);
            if (n > 0.00001f && std::isfinite(n))
                for (int i = 0; i < 4; ++i)
                    out[i] = l[i] / n;
            else
                quatCopy(out, aIn);
            return;
        }
        const float theta = std::acos(std::max(-1.0f, std::min(1.0f, dot)));
        const float s = std::sin(theta);
        const float wa = std::sin((1.0f - u) * theta) / s, wb = std::sin(u * theta) / s;
        for (int i = 0; i < 4; ++i)
            out[i] = aIn[i] * wa + b[i] * wb;
    }

    // Update 20, the record's packing: a quaternion costs 6 bytes on the wire, not 16 - the largest component is
    // left out (which one: 2 bits in the record's flags) and the other three as signed 1/32767ths; the left-out one
    // comes back as +sqrt(1 - sum), so the sender makes it positive first (q and -q are the same rotation).
    inline bool packQuat(const float qIn[4], int16_t out[3], uint16_t &omitted)
    {
        if (!quatSane(qIn))
            return false;
        float q[4];
        quatCopy(q, qIn);
        const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        for (int i = 0; i < 4; ++i)
            q[i] /= n;
        omitted = 0;
        for (uint16_t i = 1; i < 4; ++i)
            if (std::fabs(q[i]) > std::fabs(q[omitted]))
                omitted = i;
        if (q[omitted] < 0.0f) // the same rotation the short way: the kept-in component always reconstructs >= 0
            for (int i = 0; i < 4; ++i)
                q[i] = -q[i];
        int k = 0;
        for (uint16_t i = 0; i < 4; ++i)
            if (i != omitted)
            {
                float v = q[i] * 32767.0f;
                if (v > 32766.5f)
                    v = 32766.5f;
                if (v < -32766.5f)
                    v = -32766.5f;
                out[k++] = static_cast<int16_t>(v < 0.0f ? v - 0.5f : v + 0.5f);
            }
        return true;
    }

    inline void unpackQuat(const int16_t in[3], uint16_t omitted, float q[4])
    {
        float kept[3] = {static_cast<float>(in[0]) / 32767.0f, static_cast<float>(in[1]) / 32767.0f,
                         static_cast<float>(in[2]) / 32767.0f};
        float sum = 0.0f;
        for (int i = 0; i < 3; ++i)
            sum += kept[i] * kept[i];
        q[omitted] = std::sqrt(std::max(0.0f, 1.0f - sum));
        int k = 0;
        for (uint16_t i = 0; i < 4; ++i)
            if (i != omitted)
                q[i] = kept[k++];
        if (!quatSane(q)) // garbage on the wire: none rather than a broken matrix
            for (int i = 0; i < 4; ++i)
                q[i] = 0.0f;
    }

    // Where a smoothed puppet turns toward its target's orientation (no track yet): the same ease as smooth().
    inline void smoothRot(float cur[4], const float target[4], float dt)
    {
        if (!quatSane(target))
            return; // nothing to turn toward: the heading is all we have
        if (!quatSane(cur))
        {
            quatCopy(cur, target);
            return;
        }
        const float k = dt > 0.0f ? (1.0f - std::exp(-dt * 12.0f)) : 1.0f;
        quatSlerp(cur, target, k, cur);
    }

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
        HitEvent = 9,      // RELIABLE, both ways (update 13): "your copy took this much damage from my gun in MY world" - what the shooter's own
                           // game saw hit, sent to the player it hit (their health is theirs)
        Cheat = 10,        // RELIABLE, guest -> host (update 18): a cheat that changes the world, which is the host's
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
        float rot[4] = {0, 0, 0, 0}; // update 20: the FULL orientation of the body the sender is in while driving or
                                     // riding (the quaternion of its right / forward / up rows, coop_logic.h); all-zero
                                     // on foot: a walking ped never leaves the ground it stands on, its heading is its
                                     // whole turn. SA:MP carried a car's rotation this way - without it a car that flips
                                     // on one side stands flat on the other, and a stunt is only a stunt for one player.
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
        for (float f : s.rot) // update 20: appended - an older reader stops before it, a newer one needs it
            w.f32(f);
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
        for (float &f : s.rot)
            f = r.f32(); // update 20: all-zero when the sender was on foot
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
        float rot[4] = {0, 0, 0, 0}; // update 20, kind 2 only: the vehicle's full orientation (all-zero: none - a
                                    // ped, or an older sender). Carried packed: flags bit 14 says it is there, and
                                    // 3 signed 16-bit words follow aux (packQuat, above).
    };

    // Bytes one EntityRecord takes on the wire (the Snapshot's budget is computed from it): 31 as before, plus 6
    // more on the one update-20 records that carry a rotation - a vehicle (flags bit 14). The budget counts the worst
    // case, so a mixed snapshot of peds and cars still fits the datagram.
    constexpr size_t kEntityRecordBytes = 2 + 1 + 2 + 12 + 4 + 2 + 6 + 2 + 6;

    // update 20: EntityRecord.flags, the vehicle-rotation bits (kind 2 only; a ped record never sets them)
    constexpr uint16_t kRecFlagRotation = 0x4000u; // the record carries a packed quaternion
    constexpr uint16_t kRecRotationOmitShift = 12u; // bits 12..13: which of the four components was left out
    constexpr uint16_t kRecRotationOmitMask = 0x3000u;

    inline void encode(Writer &w, const EntityRecord &e)
    {
        uint16_t flags = e.flags;
        int16_t packed[3] = {0, 0, 0};
        uint16_t omitted = 0;
        if (e.kind == 2 && packQuat(e.rot, packed, omitted))
            flags = static_cast<uint16_t>(flags | kRecFlagRotation
                | (omitted << kRecRotationOmitShift));
        w.u16(e.netId);
        w.u8(e.kind);
        w.u16(e.model);
        for (float f : e.pos)
            w.f32(f);
        w.f32(e.heading);
        w.u16(flags);
        for (float f : e.vel)
            w.i16(quantizeVelocity(f));
        w.u16(e.aux);
        if (flags & kRecFlagRotation)
            for (int16_t v : packed)
                w.i16(v);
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
        for (float &f : e.rot)
            f = 0.0f;
        if (e.flags & kRecFlagRotation) // update 20: a vehicle's packed orientation, and nothing for a ped
        {
            const uint16_t omitted = (e.flags & kRecRotationOmitMask) >> kRecRotationOmitShift;
            int16_t packed[3] = {0, 0, 0};
            for (int16_t &v : packed)
                v = r.i16();
            if (e.kind == 2 && omitted < 4)
                unpackQuat(packed, omitted, e.rot);
        }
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

    // Update 13: the shooter's own game hit the other player's copy (the one our world shows of them) - the damage it
    // took there, in health points, is sent to the player it belongs to. What you see hit is what hurts: the game's own
    // bullet test (auto-aim, free aim, any weapon) instead of a ray the other side has to guess.
    struct HitEvent
    {
        uint32_t tick = 0;
        uint8_t damage = 0; // health points, 1..100
        uint8_t weapon = 0;
    };

    inline void encode(std::vector<uint8_t> &out, const HitEvent &h)
    {
        Writer w(out);
        w.u8(static_cast<uint8_t>(AppMsg::HitEvent));
        w.u32(h.tick);
        w.u8(h.damage);
        w.u8(h.weapon);
    }

    inline bool decode(Reader &r, HitEvent &h)
    {
        h.tick = r.u32();
        h.damage = r.u8();
        h.weapon = r.u8();
        return r.ok();
    }

    enum : uint8_t { kCheatTime = 1, kCheatWeather, kCheatFreezeTime, kCheatSpeed, kCheatWanted };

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
