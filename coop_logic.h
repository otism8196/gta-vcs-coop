// Pure helpers for the co-op runtime: no game, no sockets - tests cover them without the game (tests/coop). The
// runtime (coop_runtime.cpp) uses them on the raw EE RAM.
#pragma once

#include "coop_proto.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace vcs::coop
{
    // GTA's heading: 0 = north (+y), counter-clockwise, degrees 0..360 - from an entity's forward matrix row
    // (game-internals.md 12; the same arithmetic game_info.cpp shows).
    inline float headingOf(float fx, float fy)
    {
        float h = std::atan2(-fx, fy) * 57.2957795f;
        return h < 0.0f ? h + 360.0f : h;
    }

    // Heading -> forward row (headingOf's inverse).
    inline void forwardOf(float heading, float out[2])
    {
        const float r = heading * 0.0174532925f;
        out[0] = -std::sin(r);
        out[1] = std::cos(r);
    }

    // Which of the host's entities go into one Snapshot: near ones first, within the packet's budget (kMaxPayload;
    // the Snapshot header is 13 bytes, an EntityRecord up to 37 with its velocity and - for a vehicle, update 20 -
    // its rotation). `candidates` carries each record and its distance to the
    // player; far ones beyond `radius` never go (a guest far from the host sees no traffic - intended).
    inline std::vector<EntityRecord> pickSnapshot(const std::vector<std::pair<EntityRecord, float>> &candidates,
                                                 float radius, size_t budget)
    {
        std::vector<const std::pair<EntityRecord, float> *> sorted;
        sorted.reserve(candidates.size());
        for (const auto &c : candidates)
            if (c.first.netId != 0 && c.second <= radius)
                sorted.push_back(&c);
        std::sort(sorted.begin(), sorted.end(), [](const auto *a, const auto *b) { return a->second < b->second; });
        std::vector<EntityRecord> out;
        out.reserve(std::min(budget, sorted.size()));
        for (size_t i = 0; i < sorted.size() && out.size() < budget; ++i)
            out.push_back(sorted[i]->first);
        return out;
    }

    // A shot's hit: the entity nearest along the ray (its centre within `radius` metres of the line, in front,
    // within `maxDist`). Returns the index in `centres` or -1.
    inline int rayHit(const float origin[3], const float dir[3], const float centres[][3], size_t count,
                      float radius, float maxDist)
    {
        float best = maxDist;
        int bestAt = -1;
        for (size_t i = 0; i < count; ++i)
        {
            const float dx = centres[i][0] - origin[0], dy = centres[i][1] - origin[1], dz = centres[i][2] - origin[2];
            const float along = dx * dir[0] + dy * dir[1] + dz * dir[2];
            if (along < 0.5f || along > best)
                continue;
            const float ox = dx - along * dir[0], oy = dy - along * dir[1], oz = dz - along * dir[2];
            const float off = std::sqrt(ox * ox + oy * oy + oz * oz);
            if (off > radius)
                continue;
            best = along;
            bestAt = static_cast<int>(i);
        }
        return bestAt;
    }

    // Update 13: the shot's aim, the way the game's own auto-aim reads it - horizontally. The third-person camera's
    // front points DOWN at the player (a pitch of 10-20 degrees), so a ray from the shooter's head along it passes
    // below a ped standing 3 m away: the update-12 ray missed whenever the shooter was not in free aim. This one asks
    // only whether the target is in front, within a cone around the aim in the ground plane (the lateral miss may
    // grow with range) and within a generous height window (a target on stairs, a kerb). `dir` need not be level.
    // Returns the index of the target nearest along the aim, or -1.
    inline int coneHit(const float origin[3], const float dir[3], const float centres[][3], size_t count, float baseRadius,
                       float spread, float maxDist)
    {
        float hx = dir[0], hy = dir[1];
        const float hl = std::sqrt(hx * hx + hy * hy);
        if (hl < 0.05f)
            return -1; // aiming straight up or down: nothing to say about the ground plane
        hx /= hl;
        hy /= hl;
        float best = maxDist;
        int bestAt = -1;
        for (size_t i = 0; i < count; ++i)
        {
            const float dx = centres[i][0] - origin[0], dy = centres[i][1] - origin[1], dz = centres[i][2] - origin[2];
            const float along = dx * hx + dy * hy;
            if (along < 0.3f || along > best)
                continue;
            const float lateral = std::fabs(-dx * hy + dy * hx);
            if (lateral > baseRadius + spread * along)
                continue;
            if (std::fabs(dz) > 2.4f + 0.12f * along)
                continue;
            best = along;
            bestAt = static_cast<int>(i);
        }
        return bestAt;
    }

    // The weapons the game lets a ped hold, and the model each needs LOADED to be seen in the hand (the trainer's
    // table, docs/TRAINER.md: a weapon given without its model loaded is held invisible). `ammo` is what the copy of a
    // player is given - a puppet's gun is only ever for show, its bullets are the owner's.
    struct WeaponModel
    {
        uint8_t type;
        uint16_t model;
        uint16_t ammo;
    };
    inline const WeaponModel *weaponModelOf(uint8_t type)
    {
        static const WeaponModel kTable[] = {
            {1, 331, 1},   {2, 332, 1},   {3, 333, 1},   {4, 334, 1},   {5, 335, 1},   {6, 336, 1},   {7, 337, 1},
            {8, 338, 1},   {9, 339, 1},   {10, 340, 1},  {11, 341, 1},  {12, 342, 25},  {13, 342, 25}, {14, 368, 25},
            {16, 343, 25}, {17, 344, 25}, {19, 346, 500}, {20, 347, 500}, {21, 349, 500}, {22, 350, 500}, {23, 351, 500},
            {24, 353, 500}, {25, 354, 500}, {26, 355, 500}, {27, 356, 500}, {28, 352, 500}, {29, 348, 500}, {30, 357, 50},
            {31, 358, 50}, {32, 359, 25}, {33, 360, 500}, {34, 361, 500}, {35, 362, 1000}, {38, 364, 50}, {39, 367, 1},
        };
        for (const WeaponModel &w : kTable)
            if (w.type == type)
                return &w;
        return nullptr;
    }

    // MIPS code reading, for the cutscene opcodes (update 13). The old scan compared the handler table's entries with
    // three function addresses - but those are the functions the command HANDLERS CALL (the manager's load / start /
    // delete), not the handlers themselves, so it never found a match and the guest never learned the commands. This
    // walks a handler's code - through its own jal / j calls, `depth` levels down - and says which of `targets` it
    // reaches (a bit per target) and how deep the nearest one sits. The walk of one function ends at its `jr ra`
    // unless a branch still reaches past it. `mem` is the EE RAM, `mask` its address mask.
    struct CodeReach
    {
        uint32_t found = 0;       // bit i: targets[i] is called
        int depth[8] = {9, 9, 9, 9, 9, 9, 9, 9}; // 0: the handler itself calls it
    };
    inline void codeReaches(const uint8_t *mem, uint32_t mask, uint32_t start, const uint32_t *targets, size_t targetCount,
                            int depth, CodeReach &out, int level = 0, int *budget = nullptr)
    {
        int ownBudget = 48;
        if (!budget)
            budget = &ownBudget;
        if (start < 0x00100000u || start >= 0x02000000u || (start & 3u) || --*budget < 0)
            return;
        auto word = [&](uint32_t at) {
            uint32_t v;
            std::memcpy(&v, mem + (at & mask), 4);
            return v;
        };
        uint32_t maxTarget = 0;
        for (uint32_t pc = start, n = 0; n < 220; pc += 4, ++n)
        {
            const uint32_t w = word(pc);
            const uint32_t op = w >> 26;
            if (op == 3 || op == 2) // jal / j
            {
                const uint32_t to = ((w & 0x03FFFFFFu) << 2) | (pc & 0xF0000000u);
                for (size_t t = 0; t < targetCount && t < 8; ++t)
                    if (to == targets[t])
                    {
                        out.found |= 1u << t;
                        out.depth[t] = std::min(out.depth[t], level);
                    }
                if (level < depth && to != start)
                    codeReaches(mem, mask, to, targets, targetCount, depth, out, level + 1, budget);
                if (op == 2 && pc + 8 > maxTarget) // a tail call ends this function like a return
                    break;
            }
            else if ((op >= 4 && op <= 7) || (op >= 0x14 && op <= 0x17) || op == 1) // beq bne blez bgtz (+likely) regimm
            {
                const uint32_t to = pc + 4u + static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(w & 0xFFFFu)) * 4);
                if (to > pc && to > maxTarget)
                    maxTarget = to;
            }
            else if (op == 0 && w == 0x03E00008u) // jr ra
            {
                if (pc + 8 > maxTarget)
                    break;
            }
        }
    }

    // Damage a weapon type deals to a ped (an approximation of the game's weapon info; verified numbers are not
    // known without the disc - docs/COOP.md). Instant-hit guns only.
    inline float shotDamage(uint8_t weapon)
    {
        switch (weapon)
        {
        case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9: case 10: case 11: return 12.0f;
        case 19: case 20: return 25.0f;                  // pistols
        case 21: case 22: case 23: return 30.0f;         // shotguns
        case 24: case 25: case 26: return 12.0f;         // SMGs
        case 27: case 28: case 29: return 40.0f;         // rifles
        case 30: case 31: return 70.0f;                  // snipers
        case 32: return 100.0f;                          // rocket (direct)
        case 34: case 35: return 18.0f;                  // M249, minigun
        default: return 15.0f;
        }
    }

    // Where a smoothed puppet moves toward its target this frame (snapshots come at ~10 Hz, frames at 30+).
    inline void smooth(float pos[3], float &heading, const float target[3], float targetHeading, float dt)
    {
        const float k = dt > 0.0f ? (1.0f - std::exp(-dt * 12.0f)) : 1.0f;
        for (int i = 0; i < 3; ++i)
            pos[i] += (target[i] - pos[i]) * k;
        float d = targetHeading - heading;
        while (d > 180.0f)
            d -= 360.0f;
        while (d < -180.0f)
            d += 360.0f;
        heading += d * k;
        if (heading < 0.0f)
            heading += 360.0f;
        if (heading >= 360.0f)
            heading -= 360.0f;
    }

    // ---- how a remote player or puppet moves on this side -----------------------------------------------------------
    //
    // VCCoop's scheme (Parricidium/VCCoop, src/interp.cpp - a Vice City co-op that is played, which is why it is the
    // model here), adapted to this game's units (metres per second, headings in degrees):
    //   1. every state carries the SENDER'S clock (milliseconds) when it was sent;
    //   2. each peer's clock is related to ours by an offset: the smallest (our time - their time) seen, i.e. the
    //      packets that came fastest, relaxed upward 2 ms a second to follow clock drift;
    //   3. the last ten states of each entity are kept, and the entity is drawn a little IN THE PAST (kInterpDelayMs)
    //      between the two states that surround that moment - so the motion is smooth whatever the network's jitter,
    //      instead of jumping to wherever the newest packet happened to land;
    //   4. only when no state is recent enough is the entity carried on with its velocity, for at most a quarter of
    //      a second (a long silence does not send it flying);
    //   5. people on foot are interpolated linearly with a velocity taken from the positions (the game's own speed for
    //      a ped comes from its animation, not from physics); vehicles by a Hermite curve through both states'
    //      positions AND velocities, so they follow a bend instead of cutting it;
    //   6. after a long silence (a parked car is reported once a second) the old state is repeated just before the new
    //      one, else the car would be seen to creep across the whole gap; and a jump (a warp, a loaded save) clears
    //      the buffer instead of being interpolated across.
    // This replaces "pull toward the last packet" (a metre behind a running player, frozen by one lost packet).
    constexpr int kInterpDelayMs = 110;        // a player's states come every ~33-50 ms
    constexpr int kInterpDelayTrafficMs = 170; // the host's traffic comes at 10 Hz: the delay must span an interval
    constexpr int kTrackSnaps = 10;
    constexpr float kMaxExtrapolateSeconds = 0.25f;
    constexpr uint32_t kHoldAfterMs = 300;
    constexpr float kJumpMetres = 15.0f;       // a gap in position this big (plus what 60 m/s covers in the time) is a warp

    struct Snap
    {
        uint32_t t = 0; // the sender's clock, ms
        float pos[3] = {0, 0, 0};
        float vel[3] = {0, 0, 0}; // m/s
        float heading = 0;        // degrees
        float rot[4] = {0, 0, 0, 0}; // update 20: a vehicle's full orientation (all-zero: none - a ped, or an older
                                     // sender); interpolated by slerp between the two states around the drawn moment
    };

    // The relation between a peer's clock and ours.
    struct ClockSync
    {
        uint32_t offset = 0; // our ms - their ms, the smallest seen
        bool have = false;
        uint32_t relaxAt = 0;

        void sample(uint32_t senderMs, uint32_t nowMs)
        {
            const uint32_t off = nowMs - senderMs;
            const int32_t d = static_cast<int32_t>(off - offset);
            if (!have || d < 0 || d > 2000)
            {
                // the first, a faster packet than any before, or a jump (the peer's game restarted: its clock started over)
                offset = off;
                have = true;
                relaxAt = nowMs;
            }
            else if (nowMs - relaxAt >= 1000)
            {
                offset += 2; // drift: the clocks of two machines do not run at exactly the same speed
                relaxAt = nowMs;
            }
        }
        // `nowMs` of ours as the sender's clock.
        uint32_t toSender(uint32_t nowMs) const { return nowMs - offset; }
    };

    inline float lerpAngleDeg(float a, float b, float u)
    {
        float d = b - a;
        while (d > 180.0f)
            d -= 360.0f;
        while (d < -180.0f)
            d += 360.0f;
        float r = a + d * u;
        if (r < 0.0f)
            r += 360.0f;
        if (r >= 360.0f)
            r -= 360.0f;
        return r;
    }

    struct InterpTrack
    {
        Snap s[kTrackSnaps]; // oldest first
        int count = 0;

        void clear() { count = 0; }

        void push(const Snap &n)
        {
            if (count && static_cast<int32_t>(n.t - s[count - 1].t) <= 0)
                return; // late or twice (UDP)
            if (count)
            {
                const Snap &last = s[count - 1];
                const float dt = static_cast<float>(n.t - last.t) / 1000.0f;
                const float dx = n.pos[0] - last.pos[0], dy = n.pos[1] - last.pos[1], dz = n.pos[2] - last.pos[2];
                if (std::sqrt(dx * dx + dy * dy + dz * dz) > kJumpMetres + 60.0f * dt)
                    count = 0; // a warp: nothing to interpolate across
            }
            if (count && n.t - s[count - 1].t > kHoldAfterMs)
            {
                Snap hold = s[count - 1];
                hold.t = n.t - 60;
                hold.vel[0] = hold.vel[1] = hold.vel[2] = 0.0f;
                shift();
                s[count++] = hold;
            }
            shift();
            s[count++] = n;
        }

        // The state to draw at the sender's time `t` (already delayed by the caller). False when there is nothing.
        bool sample(uint32_t t, bool linear, Snap &o) const
        {
            if (!count)
                return false;
            const Snap &newest = s[count - 1];
            if (static_cast<int32_t>(t - newest.t) >= 0)
            {
                // nothing recent: carry on with the velocity, for a quarter of a second at most
                float dt = static_cast<float>(t - newest.t) / 1000.0f;
                if (dt > kMaxExtrapolateSeconds)
                    dt = kMaxExtrapolateSeconds;
                o = newest;
                if (linear)
                {
                    if (count >= 2 && newest.t > s[count - 2].t)
                    {
                        const Snap &p = s[count - 2];
                        const float f = 1000.0f / static_cast<float>(newest.t - p.t);
                        for (int k = 0; k < 3; ++k)
                            o.vel[k] = std::clamp((newest.pos[k] - p.pos[k]) * f, -60.0f, 60.0f);
                    }
                    else
                        o.vel[0] = o.vel[1] = o.vel[2] = 0.0f;
                }
                for (int k = 0; k < 3; ++k)
                    o.pos[k] += o.vel[k] * dt;
                return true;
            }
            if (static_cast<int32_t>(t - s[0].t) <= 0)
            {
                o = s[0];
                return true;
            }
            int i = count - 1;
            while (i > 1 && static_cast<int32_t>(t - s[i - 1].t) < 0)
                --i;
            const Snap &a = s[i - 1], &b = s[i];
            const float spanMs = static_cast<float>(b.t - a.t);
            const float u = static_cast<float>(t - a.t) / spanMs;
            const float D = spanMs / 1000.0f, u2 = u * u, u3 = u2 * u;
            const float h00 = 2 * u3 - 3 * u2 + 1, h10 = u3 - 2 * u2 + u, h01 = -2 * u3 + 3 * u2, h11 = u3 - u2;
            o = b;
            o.t = t;
            for (int k = 0; k < 3; ++k)
            {
                if (linear)
                {
                    o.pos[k] = a.pos[k] + (b.pos[k] - a.pos[k]) * u;
                    o.vel[k] = (b.pos[k] - a.pos[k]) / D;
                }
                else
                {
                    o.pos[k] = h00 * a.pos[k] + h10 * D * a.vel[k] + h01 * b.pos[k] + h11 * D * b.vel[k];
                    o.vel[k] = a.vel[k] + (b.vel[k] - a.vel[k]) * u;
                }
            }
            o.heading = lerpAngleDeg(a.heading, b.heading, u);
            // update 20: the orientation turns the same way - between the two states, the short way round. A track
            // that never carried one (a ped: heading only) stays without, all zeros.
            if (quatSane(a.rot) && quatSane(b.rot))
                quatSlerp(a.rot, b.rot, u, o.rot);
            else if (quatSane(b.rot))
                quatCopy(o.rot, b.rot);
            else if (quatSane(a.rot))
                quatCopy(o.rot, a.rot);
            else
                for (int i = 0; i < 4; ++i)
                    o.rot[i] = 0.0f;
            return true;
        }

    private:
        void shift()
        {
            if (count == kTrackSnaps)
            {
                for (int i = 1; i < count; ++i)
                    s[i - 1] = s[i];
                --count;
            }
        }
    };

    // A position the game may be handed: finite and inside the map. VCCoop's crash reports have a guest whose entity got a
    // NaN / absurd matrix: the game then files it in a world sector outside its grid and corrupts its collision lists
    // (a crash far from the cause). Everything this module writes into the game goes through this first.
    inline bool sanePosition(const float p[3])
    {
        for (int i = 0; i < 3; ++i)
            if (!(std::fabs(p[i]) <= 12000.0f)) // NaN fails the comparison
                return false;
        return true;
    }

    // Is `tick` newer than `newest`, with the frame counter allowed to start over? A peer whose game restarted (it
    // rejoined) counts from 0 again; taking that for "old" and dropping every state it sends is how a rejoined player
    // stayed invisible. A tick that is far behind (more than `restartGap` frames, ~10 s) is a restart, not a late packet.
    constexpr uint32_t kTickRestartGap = 600;
    inline bool tickAccepted(uint32_t tick, uint32_t newest, bool &restarted)
    {
        restarted = false;
        if (newest == 0 || tick >= newest)
            return true;
        if (newest - tick > kTickRestartGap)
        {
            restarted = true;
            return true;
        }
        return false; // a packet that arrived after a newer one
    }
}
