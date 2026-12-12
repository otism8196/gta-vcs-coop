// See coop_runtime.h. Everything runs on the game thread, at the frame kick; addresses in coop_addrs.h, maths in
// coop_logic.h, scripts in coop_scm.h (run by the rig on the game's own VM).
#include "coop/coop_runtime.h"

#include "coop/coop_addrs.h"
#include "coop/coop_keys.h"
#include "coop/coop_log.h"
#include "coop/coop_logic.h"
#include "coop/coop_outfits.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace vcs::coop
{
    namespace
    {
        // every line goes through the co-op's logger: time since the run began, the role, repeats counted (coop_log.h)
        void log(const char *format, ...) __attribute__((format(printf, 1, 2)));
        void log(const char *format, ...)
        {
            va_list args;
            va_start(args, format);
            logger::Log::get().vline(format, args);
            va_end(args);
        }

        bool finiteVec(const float p[3])
        {
            return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]);
        }

        // A position a living player can really be at: finite, not the world's origin (an unplaced ped sits at 0, 0,
        // and a ped the game has not put anywhere yet reads -0.0 there), not under the map (the ped that "fell
        // through": the world has nothing below -30 that is not a bug).
        bool sanePos(const float p[3])
        {
            return finiteVec(p) && !(p[0] == 0.0f && p[1] == 0.0f) && p[2] > -30.0f && p[2] < 2000.0f;
        }

        float dist2D2(const float a[3], const float b[3])
        {
            const float dx = a[0] - b[0], dy = a[1] - b[1];
            return dx * dx + dy * dy;
        }

        // The ped models proven in game (docs: GON_C3's thugs are 22, MAR_A1's shopkeeper 152) - the outfit list's
        // fallback until the game has looked at its own models.
        constexpr uint16_t kFallbackPedModel = 22; // the other player is shown in this when their look will not load

        // records that fit one datagram: the Snapshot's header is 13 bytes, a record kEntityRecordBytes (29 with its velocity)
        constexpr size_t kSnapshotBudget = (kMaxPayload - 16) / kEntityRecordBytes;
        constexpr size_t kMaxPedPuppets = 24;  // the ped pool holds 70
        constexpr size_t kMaxVehiclePuppets = 12;
        constexpr uint16_t kOwnCarNetId = 0xFFFFu; // on the wire: "my own local car", not one of the host's
        constexpr uint16_t kVehicleNetIdBit = 0x8000u; // a snapshot netId's bit 15: a vehicle (bit 14 unused)

        uint32_t rd32At(const uint8_t *ram, uint32_t a) { uint32_t v; std::memcpy(&v, ram + (a & kRamMask), 4); return v; }

        // A run of [A-Z0-9_] bytes at `at`: a cutscene's name, or a model's.
        std::string tokenAt(const uint8_t *ram, uint32_t at, size_t maxChars)
        {
            std::string s;
            for (size_t i = 0; i < maxChars; ++i)
            {
                const char c = static_cast<char>(ram[(at + i) & kRamMask]);
                if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
                    s += c;
                else
                    break;
            }
            return s.size() >= 3 ? s : std::string();
        }

        // The handler-table scan (findCutsceneOpcodes) compares entries against the three known functions - but the
        // game's own build routes some commands through a thunk, a little stub that jumps to the real function (the
        // real run found nothing: its cutscene handlers sit behind such stubs). Read the stub's target:
        //   j target                                  (opcode 2)
        //   lui t9, hi; addiu t9, t9, lo; jr t9       (opcodes 0x0F, 0x09, jr)
        uint32_t thunkTarget(const uint8_t *ram, uint32_t at)
        {
            const uint32_t w0 = rd32At(ram, at), w1 = rd32At(ram, at + 4), w2 = rd32At(ram, at + 8);
            if ((w0 >> 26) == 2) // j target: the 26-bit word, in the stub's own 256 MB region
                return ((w0 & 0x03FFFFFFu) << 2) | (at & 0xF0000000u);
            if ((w0 >> 26) == 0x0F && (w1 >> 26) == 0x09 && (w2 & 0x3Fu) == 0x08) // lui/addiu/jr through t9
                return ((w0 & 0xFFFFu) << 16) + static_cast<uint32_t>(static_cast<int16_t>(w1 & 0xFFFFu));
            return 0; // not a shape we can follow (a GOT-style load: the hooks will learn the number instead)
        }
    }

    std::atomic<int> Runtime::s_exitCode{0};

    // ---- the runtime's private structs -----------------------------------------------------------------------------

    // A one-shot script we are waiting for. Its outputs (the locals the commands wrote) are read the frame after
    // it finished, while the slot is still ours - before the game reuses it (game-internals.md 11d). When the game
    // took the slot back first (onLost), the script did run - the world holds what it made; the caller recovers the
    // result there (coop_runtime.cpp's marks) or has another go.
    struct Runtime::Pending
    {
        uint32_t slot = 0;
        double started = 0.0;
        std::function<void(uint8_t *ram, const uint32_t *locals)> onDone; // locals[0..7]
        std::function<void(uint8_t *ram)> onLost;                        // the slot went to the game's scripts
    };

    // An entity of the host's world the guest shows: created by a script, moved by writing its matrix, removed
    // through the game's own fade-out flag.
    struct Runtime::Puppet
    {
        Gait gait;
        uint16_t netId = 0;  // the host's pool handle: the key; a changed handle is a different entity
        uint16_t handle = 0; // our entity's script handle (in our own pool)
        uint16_t model = 0;
        uint8_t kind = 0;    // 1 ped, 2 vehicle
        float pos[3] = {0, 0, 0}, heading = 0;         // where we draw it (smoothed)
        float target[3] = {0, 0, 0}, targetHeading = 0;
        InterpTrack track;                             // the host's states of it: drawn kInterpDelayTrafficMs in the past
        bool creating = false;
        int misses = 0;                                // snapshots without this netId
        bool animGroupApplied = false; // the walk / run / idle anim set was given to this ped (update 8)
        bool running = false;          // its running flag as we last set it (SET_CHAR_RUNNING by speed)
    };

    // The other player, as a ped (and a vehicle) in our world: the host shows the guest, the guest shows the host.
    struct Runtime::RemotePlayer
    {
        Gait gait;
        uint16_t seatHandle = 0;
        double enterAt = -1.0, leaveAt = -1.0;
        float pos[3] = {0, 0, 0}, heading = 0; // where we draw them (interpolated, see advanceRemote)
        float vel[3] = {0, 0, 0};              // their velocity there (m/s), written as the game's move speed
        uint16_t pedHandle = 0;                // our puppet ped's script handle
        uint16_t pedModelUsed = 0;             // what the puppet wears (re-made when it changes)
        uint16_t vehHandle = 0;                // our puppet vehicle (0: none)
        bool vehIsRemoteEntity = false;        // host: they drive one of OUR entities, we only move it
        bool warpedIn = false;                 // the ped sits in the vehicle
        bool warpedAsPassenger = false;        // ... in the passenger seat (bit 5 of their flags)
        bool animGroupApplied = false;         // the walk / run / idle set was given to their ped (update 8)
        bool running = false;                  // their ped's running flag as we last set it
    };

    namespace
    {
        const char *sessionStateName(Session::State s)
        {
            switch (s)
            {
            case Session::State::Idle: return "idle";
            case Session::State::Listening: return "listening";
            case Session::State::Connecting: return "connecting";
            case Session::State::Connected: return "connected";
            case Session::State::Failed: return "failed";
            }
            return "?";
        }
    }

    const char *statusName(Status s)
    {
        switch (s)
        {
        case Status::Off: return "off";
        case Status::Listening: return "host:listening";
        case Status::Connecting: return "guest:connecting";
        case Status::Connected: return "connected";
        case Status::Failed: return "failed";
        }
        return "?";
    }

    // ---- construction / start-up -----------------------------------------------------------------------------------

    Runtime::Runtime(Config config, uint32_t gameId, Hooks hooks)
        : m_config(std::move(config)), m_gameId(gameId), m_hooks(std::move(hooks))
    {
        m_host = m_config.mode == Mode::Host;
        m_self.name = m_config.name;
        m_self.outfit = m_config.outfit;
        m_session.setGameId(gameId);
        m_session.setLocal(m_self);
        m_session.setCallbacks({
            [this](const PeerInfo &peer) {
                m_peer = peer;
                m_status.store(Status::Connected, std::memory_order_relaxed);
                m_everConnected = true;
                m_cutsceneOpsSent = false; // a new peer is told the cutscene commands afresh
                // The new peer's counters and clock start over: its game may have restarted, and "newer than the newest
                // I ever saw" would then drop EVERY state it sends - a rejoined player who never shows up.
                m_newestPeerTick = m_newestShotTick = m_newestSnapshotTick = 0;
                m_peerState = PlayerState{};
                m_peerClock = ClockSync{};
                m_hostClock = ClockSync{};
                m_peerTrack.clear();
                for (Puppet &p : m_puppets)
                    p.track.clear();
                m_statesReceived = m_snapshotsReceived = m_staleDropped = m_tickRestarts = 0;
                m_lastPeerArea = 0;
                log("%s: '%s' is with us (outfit %u)", m_host ? "host" : "guest", peer.name.c_str(), peer.outfit);
            },
            [this](const std::string &reason) {
                m_fail = reason;
                {
                    // how the link was doing when it ended: a bad connection looks different from a bad build
                    const LinkStats ls = m_session.stats();
                    log("disconnected: %s  |  link: %d ms round trip, %u of %u reliable messages resent, %u unacknowledged, "
                        "%u datagrams out / %u in, silent for %.1f s",
                        reason.c_str(), ls.rttMs, ls.resends, ls.reliableSent, ls.unacknowledged, ls.datagramsSent,
                        ls.datagramsReceived, ls.silentFor);
                }
                if (m_host)
                {
                    m_status.store(Status::Listening, std::memory_order_relaxed);
                    m_peerDropped = true; // its ped goes at the next frame kick (the game thread)
                }
                else
                    m_status.store(Status::Failed, std::memory_order_relaxed);
            },
            [this](bool reliable, const uint8_t *data, size_t size) { onMessage(reliable, data, size); },
        });
    }

    // The seats, both roles, every frame (buildPlayerState has already set m_seatRole / m_seatCarHandle /
    // m_seatCarNetId for this frame). Puppet cars are made frozen (they are moved by the host's snapshots), and a
    // frozen car cannot be driven: the guest taking the wheel unfreezes the car, leaving it freezes it where it
    // stands and holds the host's snapshots off it for 2.5 s. A passenger seat is left alone: the host drives on
    // (its car keeps moving; freezing ours would leave it standing here while the host's world drives it away).
    //
    // And the exit guard (update 8): the death on leaving the host's car was this - the game's own exit path makes
    // the emptied car ambient, the car cull (CCarCtrl) flags it bRemoveFromWorld, and the NEXT frame's world remove
    // pass deletes the car - and a removed car DELETES ITS OCCUPANTS, the ped still climbing out (the game's own
    // [world] log said "car vanished in view ... removed from 0x198480", the remove pass, right at every exit).
    // guardCar() clears that flag at every frame kick while we sit in the car and for a few seconds after we leave
    // it (the cull runs after the world pass, so the kick in between always wins); a death inside the window is
    // undone where the player stands (visitorMode's exit grace), instead of a respawn warp to the host.
    void Runtime::takeSeat(uint8_t *ram, double now)
    {
        const bool seated = m_seatRole != 0;
        const bool seatedDriver = m_seatRole == 1;
        const uint16_t seatHandle = m_seatCarHandle;

        if (seated && m_wheelHandle != seatHandle)
        {
            // a seat we were not in last frame
            if (m_wheelHandle != 0)
                takeSeatLeave(ram, now); // straight from one car into another: leave the old one first
            m_wheelHandle = seatHandle;
            m_wheelRole = m_seatRole;
            m_wheelNetId = m_seatCarNetId;
            m_wheelModel = 0;
            if (uint32_t e = 0; seatHandle && handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, seatHandle, e))
                m_wheelModel = rd16(ram, e + kEntModel);
            m_guardCarHandle = seatHandle;
            m_guardCarUntil = now + 30.0; // while seated: renewed at the bottom, every frame
            if (!m_host && seatedDriver && seatHandle && m_seatCarNetId && m_seatCarNetId != kOwnCarNetId)
            {
                // the guest takes the wheel of one of the host's cars: unfreeze it, it answers our pad now
                Scm code;
                code.op(kOpFreezeCarPosition).i(static_cast<int32_t>(seatHandle)).b(false);
                if (runScript(ram, code))
                {
                    if (m_heldNetId == m_seatCarNetId)
                        m_heldUntil = 0.0; // back in the car we had just left
                    log("took the wheel of the host's car (netId %04X, model %u): unfrozen, it answers our pad now",
                        m_seatCarNetId, static_cast<unsigned>(m_wheelModel));
                }
                else
                    m_wheelHandle = m_wheelNetId = 0; // no free slot this frame: the next frame tries again
            }
        }
        else if (!seated && m_wheelHandle != 0)
            takeSeatLeave(ram, now);

        if (seated && m_guardCarHandle == seatHandle)
            m_guardCarUntil = std::max(m_guardCarUntil, now + 1.0); // armed while we sit in it
    }

    // We left the car m_wheelHandle points at (or are about to: a seat-to-seat hop).
    void Runtime::takeSeatLeave(uint8_t *ram, double now)
    {
        const bool wasDriver = m_wheelRole == 1 && m_wheelNetId != 0 && m_wheelNetId != kOwnCarNetId;
        if (!m_host && wasDriver)
        {
            // the driver's seat of a host car: freeze it where it stands, hold the host's snapshots off it
            log("left the host's car (netId %04X, model %u): frozen where it stands, not moved from the host's "
                "picture for 2.5 s",
                m_wheelNetId, m_wheelModel);
            m_heldNetId = m_wheelNetId;
            m_heldUntil = now + 2.5;
            m_leftWheelAt = now;
            if (m_wheelHandle)
            {
                Scm code;
                code.op(kOpFreezeCarPosition).i(static_cast<int32_t>(m_wheelHandle)).b(true);
                runScript(ram, code);
            }
        }
        else if (!m_host)
            m_leftWheelAt = now; // a passenger seat, or our own local car: no freeze (the host's car moves on)
        // the guard and the grace cover the climb-out (the driver's exit is the longer window: the door animation)
        m_guardCarHandle = m_wheelHandle;
        m_guardCarUntil = now + (wasDriver ? 5.0 : 2.5);
        m_exitGraceUntil = now + (wasDriver ? 4.0 : 3.0);
        m_wheelNetId = m_wheelHandle = m_wheelModel = 0;
        m_wheelRole = 0;
    }

    // The exit guard's teeth: the car we sit in (or just left) must not be removed from under us. The game's cull
    // flags it in its car step (after the world's remove pass); this runs at the frame kick before every game
    // frame, so the flag never survives into a remove pass while the guard is armed.
    void Runtime::guardCar(uint8_t *ram)
    {
        if (m_lastNow >= m_guardCarUntil || m_guardCarHandle == 0)
            return;
        uint32_t entity = 0;
        if (!handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, m_guardCarHandle, entity))
            return; // already gone (the host's world dropped it, or a resync): nothing to protect
        const uint32_t high = rd32(ram, entity + kEntFlags + 4);
        if (high & 1u) // bit 32 of the 64-bit entity flags: bRemoveFromWorld
        {
            wr32(ram, entity + kEntFlags + 4, high & ~1u);
            if (m_lastNow - m_leftWheelAt < 6.0)
                log("the car we just left was flagged for removal while we climbed out: the guard kept it "
                    "(netId %04X)",
                    m_heldNetId ? m_heldNetId : m_seatCarNetId);
        }
    }

    // The passenger key (F10, remappable - "Ride as passenger"): warp our player into the passenger seat of the
    // nearest car. On the guest those are the host's cars (the traffic puppets, and the host's own when they drive);
    // on the host the real ones - the car the guest drives is among them, so either player can ride while the other
    // drives. WARP_CHAR_INTO_CAR_AS_PASSENGER (0x0298, the Sanny list): seat 0 is the front passenger seat.
    void Runtime::passengerSeat(uint8_t *ram, double now)
    {
        (void)now;
        const uint32_t ped = playerPed(ram);
        if (!ped || !inGame(ram) || m_seatRole != 0)
            return; // already in a car (use the game's own exit)
        float from[3] = {rdf(ram, ped + kEntMatrixPos), rdf(ram, ped + kEntMatrixPos + 4),
                         rdf(ram, ped + kEntMatrixPos + 8)};
        if (!sanePos(from))
            return;

        // candidates: every vehicle the co-op can see near us
        uint16_t best = 0;
        float bestDist = 8.0f * 8.0f; // within 8 m
        auto consider = [&](uint16_t handle) {
            uint32_t e = 0;
            if (!handle || !handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, handle, e))
                return;
            const float p[3] = {rdf(ram, e + kEntMatrixPos), rdf(ram, e + kEntMatrixPos + 4),
                                rdf(ram, e + kEntMatrixPos + 8)};
            if (!sanePos(p))
                return;
            const float d = dist2D2(p, from);
            if (d < bestDist)
            {
                bestDist = d;
                best = handle;
            }
        };
        if (!m_host)
        {
            for (const Puppet &p : m_puppets)
                if (p.kind == 2 && p.handle)
                    consider(p.handle);
            if (m_remote && m_remote->vehHandle)
                consider(m_remote->vehHandle); // the host's own car (their state drives it)
        }
        else
        {
            uint32_t entries, flags, size;
            if (poolOf(ram, kVehiclePoolPtr, entries, flags, size))
                for (uint32_t slot = 0; slot < size; ++slot)
                {
                    if (rd8(ram, flags + slot) & 0x80)
                        continue;
                    const uint32_t e = entries + slot * kVehiclePoolEntrySize;
                    if (rd32(ram, e + kEntFlags + 4) & 1u)
                        continue; // on its way out
                    consider(static_cast<uint16_t>((slot << 8) | (rd8(ram, flags + slot) & 0x7F)));
                }
        }
        if (!best)
        {
            log("ride as passenger: no car within 8 m");
            return;
        }
        if (m_enterHandle) // pressed again while walking to the door: get in now
        {
            warpSelfPassenger(ram, m_enterHandle);
            return;
        }
        uint32_t e = 0;
        if (!handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, best, e))
            return;
        const bool walk = carSpeed(ram, e) < 2.0f;
        Scm code;
        code.op(kOpLockCarDoors).i(static_cast<int32_t>(best)).i(1);
        if (walk)
            code.op(kOpSetCharObjEnterPassenger).player().i(static_cast<int32_t>(best));
        else
            code.op(kOpWarpCharIntoCarAsPassenger).player().i(static_cast<int32_t>(best)).i(0); // seat 0
        if (runScript(ram, code))
        {
            if (walk)
            {
                m_enterHandle = best;
                m_enterAt = m_lastNow;
            }
            else
                m_passengerWarpAt = m_lastNow;
            m_guardCarHandle = best;
            m_guardCarUntil = m_lastNow + 30.0; // while seated, renewed by takeSeat
            log("riding as a passenger (car %04X, %s): the wheel stays with %s", best,
                walk ? "walking to the door" : "warped, it is moving", m_host ? "whoever drives it" : "the host");
        }
    }

    float Runtime::carSpeed(const uint8_t *ram, uint32_t entity) const
    {
        const float vx = rdf(ram, entity + kEntMoveSpeed), vy = rdf(ram, entity + kEntMoveSpeed + 4);
        const float v = std::sqrt(vx * vx + vy * vy) * 50.0f;
        return std::isfinite(v) ? v : 100.0f;
    }

    // Teleporting a ped every frame never plays a walk: the move state comes from what the ped is TRYING to do. So a
    // moving puppet is given a walk / run objective a little ahead of where the other side's ped is, and only pulled
    // gently toward the true position; a standing one is placed exactly (idle animation). A ped that keeps falling
    // more than 3 m behind (a wall, an objective the game drops) goes back to plain teleporting.
    void Runtime::animatePed(uint8_t *ram, uint16_t handle, uint32_t entity, Gait &g, const float pos[3], float heading,
                             const float vel[3])
    {
        if (!entity || !sanePosition(pos))
            return;
        const float still[3] = {0.0f, 0.0f, 0.0f};
        const float speed = std::sqrt(vel[0] * vel[0] + vel[1] * vel[1]);
        if (!g.prepared)
        {
            Scm code; // a puppet must not decide to flee or fight on its own
            code.op(kOpClearCharThreatSearch).i(static_cast<int32_t>(handle));
            code.op(kOpSetCharHeedThreats).i(static_cast<int32_t>(handle)).b(false);
            g.prepared = runScript(ram, code) != 0;
        }
        if (g.teleport)
        {
            writePose(ram, entity, pos, heading, vel);
            return;
        }
        int want = g.mode == 0 ? (speed > 0.6f ? 1 : 0) : (speed < 0.3f ? 0 : g.mode);
        if (want != 0)
            want = speed > (g.mode == 2 ? 2.2f : 2.9f) ? 2 : 1;
        if (want == 0)
        {
            if (g.mode != 0)
            {
                Scm code;
                code.op(kOpSetCharObjNoObj).i(static_cast<int32_t>(handle));
                if (runScript(ram, code))
                    g.mode = 0;
            }
            writePose(ram, entity, pos, heading, still);
            return;
        }
        const float x = rdf(ram, entity + kEntMatrixPos), y = rdf(ram, entity + kEntMatrixPos + 4);
        const float z = rdf(ram, entity + kEntMatrixPos + 8);
        const float dx = pos[0] - x, dy = pos[1] - y;
        if (!(dx * dx + dy * dy < 9.0f) || std::fabs(pos[2] - z) > 2.0f)
        {
            writePose(ram, entity, pos, heading, vel);
            if (g.mode != 0 && m_lastNow - g.orderedAt < 2.0)
            {
                if (m_lastNow - g.windowAt > 10.0)
                {
                    g.windowAt = m_lastNow;
                    g.snaps = 0;
                }
                if (++g.snaps >= 6)
                {
                    g.teleport = true;
                    log("ped %04X does not keep up on its walk objective: moved by teleport from here", handle);
                }
            }
        }
        else
        {
            wrf(ram, entity + kEntMatrixPos, x + dx * 0.04f);
            wrf(ram, entity + kEntMatrixPos + 4, y + dy * 0.04f);
        }
        const float lead = want == 2 ? 4.0f : 2.0f;
        const float gx = pos[0] + vel[0] / std::max(speed, 0.01f) * lead;
        const float gy = pos[1] + vel[1] / std::max(speed, 0.01f) * lead;
        const float mx = gx - g.goal[0], my = gy - g.goal[1];
        const double since = m_lastNow - g.orderedAt;
        if (m_clockRunning && m_ordersThisFrame < 6 &&
            (want != g.mode || (since > 0.3 && mx * mx + my * my > 1.0f) || since > 1.5))
        {
            Scm code;
            code.op(want == 2 ? kOpCharRunTo : kOpCharWalkTo).i(static_cast<int32_t>(handle)).f(gx).f(gy);
            if (runScript(ram, code))
            {
                ++m_ordersThisFrame;
                if (!m_gaitLogged)
                {
                    m_gaitLogged = true;
                    log("animating puppets by objective (%s %04X)", want == 2 ? "run" : "walk", handle);
                }
                g.mode = want;
                g.goal[0] = gx;
                g.goal[1] = gy;
                g.orderedAt = m_lastNow;
            }
        }
    }

    void Runtime::warpSelfPassenger(uint8_t *ram, uint16_t car)
    {
        Scm code;
        code.op(kOpSetCharObjNoObj).player();
        code.op(kOpWarpCharIntoCarAsPassenger).player().i(static_cast<int32_t>(car)).i(0);
        if (runScript(ram, code))
        {
            m_passengerWarpAt = m_lastNow;
            m_enterHandle = 0;
        }
    }

    void Runtime::tickEnter(uint8_t *ram, double now)
    {
        if (!m_enterHandle)
            return;
        const uint32_t ped = playerPed(ram);
        uint32_t car = 0;
        if (!ped || !handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, m_enterHandle, car))
        {
            m_enterHandle = 0;
            return;
        }
        m_guardCarHandle = m_enterHandle;
        m_guardCarUntil = std::max(m_guardCarUntil, now + 3.0);
        if (rd32(ram, ped + kPedVehicle) == car)
        {
            m_passengerWarpAt = m_lastNow; // seated: buildPlayerState reports the ride from this
            const uint16_t boarded = m_enterHandle;
            m_enterHandle = 0;
            const uint16_t guestIn = m_peerState.vehicleNetId != kOwnCarNetId
                                         ? static_cast<uint16_t>(m_peerState.vehicleNetId & ~kVehicleNetIdBit)
                                         : 0;
            if (guestIn != 0 && guestIn == boarded)
                log("seated in car %04X with the other player in it too: the wheel stays theirs, and the "
                    "snapshots keep the car coming for their side",
                    boarded);
        }
        else if (now - m_enterAt > 5.0 || carSpeed(ram, car) > 3.0f)
        {
            log("the walk to the passenger door did not finish: warping in");
            warpSelfPassenger(ram, m_enterHandle);
        }
    }

    // The car the other player drives: its doors are locked in our game, so F cannot drag them out (their game
    // would never hear of it, and both would fight over the car). Riding along goes through the passenger seat.
    void Runtime::lockPeerCar(uint8_t *ram, double now, uint16_t car)
    {
        if (car == m_lockedCar && (!car || now - m_lockedAt < 2.0))
            return;
        Scm code;
        uint32_t e = 0;
        if (m_lockedCar && m_lockedCar != car &&
            handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, m_lockedCar, e))
            code.op(kOpLockCarDoors).i(static_cast<int32_t>(m_lockedCar)).i(1);
        if (car)
            code.op(kOpLockCarDoors).i(static_cast<int32_t>(car)).i(2);
        if (code.empty() || runScript(ram, code))
        {
            m_lockedCar = car;
            m_lockedAt = now;
        }
    }

    // The guest's sky: the host's weather pair and blend every frame, and - outdoors - the colour override an
    // interior's script may have left on (the guest's scripts sleep, so nobody else would clear it).
    void Runtime::syncSky(uint8_t *ram, double now)
    {
        if (m_newestSnapshotTick != 0 && m_lastSnapshot.hasWeather)
        {
            wr16(ram, kWeatherOld, m_lastSnapshot.weatherOld);
            wr16(ram, kWeatherNew, m_lastSnapshot.weatherNew);
            wrf(ram, kWeatherInterp, static_cast<float>(m_lastSnapshot.weatherInterp) / 65535.0f);
        }
        if ((rd32(ram, kCurrArea) & 0xFFu) == 0 && !m_cutsceneActive && now - m_skyFixAt >= 5.0)
        {
            Scm code;
            code.op(kOpReleaseWeather);
            code.op(kOpClearExtraColours).i(0);
            if (runScript(ram, code))
                m_skyFixAt = now;
        }
    }

    // Give a ped the local player's animation group, so the game's own move-state machinery has a walk / run / idle
    // set to play on it - a script-created ped plays nothing (T-pose) until it is told which set to use. The group
    // is read live off the player (GET_ANIM_GROUP_FROM_CHAR -> local 0 -> SET_ANIM_GROUP_FOR_CHAR): no group
    // number is guessed, and the player's set is always loaded. False: the VM had no free slot - try again next
    // frame (the ped T-poses until then).
    bool Runtime::applyAnimGroup(uint8_t *ram, uint16_t handle)
    {
        if (!handle || !inGame(ram) || !playerPed(ram))
            return true; // nothing to apply to: done as far as this ped goes
        Scm code;
        code.op(kOpGetAnimGroupFromChar).player().local(0); // the player's group -> local 0
        code.op(kOpSetAnimGroupForChar).i(static_cast<int32_t>(handle)).local(0);
        if (!runScript(ram, code))
            return false;
        if (!m_animGroupLogged)
        {
            m_animGroupLogged = true;
            log("the puppet peds walk now: %04X was given the player's own animation set (the group read live off "
                "the player with GET_ANIM_GROUP_FROM_CHAR)",
                handle);
        }
        return true;
    }

    // The running flag by the speed the host's snapshots show (walk ~1.7 m/s, run ~4): set on change only, with a
    // gap between the two thresholds so a ped at the boundary does not flip every frame. The group is applied here
    // too (the first frame a puppet ped exists) - one place for everything that makes a puppet animate.
    void Runtime::driveAnimState(uint8_t *ram, double now, uint16_t handle, bool &running, bool &animApplied,
                                 float speed2D)
    {
        (void)now;
        if (!handle)
            return;
        if (!animApplied)
            animApplied = applyAnimGroup(ram, handle); // a busy VM: the next frame tries again
        const bool wantRun = running ? speed2D > 2.4f : speed2D > 3.4f;
        if (wantRun == running)
            return;
        Scm code;
        code.op(kOpSetCharRunning).i(static_cast<int32_t>(handle)).b(wantRun);
        if (runScript(ram, code))
            running = wantRun;
    }

    // F11 (F10 until update 8). The animation of a ped that is moved by teleporting (every puppet) is whatever the
    // ped's own state says; the fields
    // that say "walking" / "running" are not known for this game. This writes the whole of two peds - ours, which animates,
    // and the other player's puppet, which does not - into the log as hex words, once per press. Standing still, walking,
    // running, in that order, give three pictures of each; tools/pedprobe.py reads them out of a log or a report and lists the
    // words that follow the movement in ours and sit still in the puppet's.
    void Runtime::pedProbe(uint8_t *ram)
    {
        ++m_probeCount;
        const uint32_t own = playerPed(ram);
        uint32_t puppet = 0;
        if (m_remote && m_remote->pedHandle)
            handleToEntity(ram, kPedPoolPtr, kPedPoolEntrySize, m_remote->pedHandle, puppet);
        auto dump = [&](const char *who, uint32_t ped) {
            if (!ped)
            {
                logger::Log::get().raw("PEDPROBE #%u %s: none", m_probeCount, who);
                return;
            }
            float speed = 0.0f;
            for (int i = 0; i < 3; ++i)
                speed += std::fabs(rdf(ram, ped + kEntMoveSpeed + 4u * static_cast<uint32_t>(i)));
            logger::Log::get().raw("PEDPROBE #%u %s: ped %08X size %u move speed (sum of |xyz|, game units) %.4f", m_probeCount,
                                   who, ped, kPedPoolEntrySize, speed);
            for (uint32_t at = 0; at < kPedPoolEntrySize; at += 32)
            {
                char line[160];
                int n = std::snprintf(line, sizeof line, "PEDPROBE #%u %s +%04X:", m_probeCount, who, at);
                for (uint32_t w = 0; w < 8 && at + 4 * w < kPedPoolEntrySize; ++w)
                    n += std::snprintf(line + n, sizeof line - static_cast<size_t>(n), " %08X", rd32(ram, ped + at + 4 * w));
                logger::Log::get().raw("%s", line);
            }
        };
        dump("own", own);
        dump("puppet", puppet);
    }

    // Every ten seconds: the numbers that tell "what state is this game in" without guessing - the world the player is
    // in (area, whether a cutscene holds it), who is where, what the link is doing. One line, so it is easy to scan.
    void Runtime::diagLine(uint8_t *ram, double now)
    {
        if (now - m_lastDiag < 10.0)
            return;
        m_lastDiag = now;
        const uint32_t mgr = rd32(ram, kCutsceneMgrPtr);
        const unsigned mgrState = mgr ? rd8(ram, mgr + 0x34) : 0;
        const LinkStats ls = m_session.stats();
        const uint32_t body = playerPed(ram);
        const float px = body ? rdf(ram, body + kEntMatrixPos) : 0.0f;
        const float py = body ? rdf(ram, body + kEntMatrixPos + 4) : 0.0f;
        const float pz = body ? rdf(ram, body + kEntMatrixPos + 8) : 0.0f;
        size_t alive = 0;
        for (const Puppet &p : m_puppets)
            alive += p.handle != 0 ? 1 : 0;
        logger::Log::get().raw("diag: area %u (peer %u) | cutscene manager %u | player (%.0f, %.0f, %.0f) | link %s %d ms "
                               "%u/%u resent | states %u (stale %u, restarts %u) snapshots %u | puppets %zu/%zu | weather %u>%u %.2f",
                               rd32(ram, kCurrArea) & 0xFFu, static_cast<unsigned>(m_peerState.area), mgrState, px, py, pz,
                               status() == Status::Connected ? "up" : "DOWN", ls.rttMs, ls.resends, ls.reliableSent,
                               m_statesReceived, m_staleDropped, m_tickRestarts, m_snapshotsReceived, alive,
                               m_puppets.size(), rd8(ram, kWeatherOld), rd8(ram, kWeatherNew), rdf(ram, kWeatherInterp));
    }

    Runtime::~Runtime()
    {
        m_session.close();
    }

    bool Runtime::start(std::string &error)
    {
        if (m_config.mode == Mode::Off)
            return true;
        if (m_config.mode == Mode::Host)
        {
            log("host: binding UDP %u (gameId %08X, the guest must run this same build)", m_config.port, m_gameId);
            if (!m_session.host(m_config.port))
            {
                error = "UDP port " + std::to_string(m_config.port) + " is taken (another host already?)";
                log("host: could not bind UDP %u - the game runs without co-op", m_config.port);
                m_status.store(Status::Failed, std::memory_order_relaxed);
                return false;
            }
            m_status.store(Status::Listening, std::memory_order_relaxed);
            log("hosting on UDP port %u (forward it, or use a VPN - there is no NAT traversal)", m_config.port);
        }
        else
        {
            log("guest: joining %s:%u (gameId %08X, the host must run this same build)", m_config.address.c_str(),
                m_config.port, m_gameId);
            if (!m_session.join(m_config.address, m_config.port, 0.0))
            {
                error = "cannot resolve " + m_config.address;
                log("guest: cannot resolve %s - the game runs without co-op", m_config.address.c_str());
                m_status.store(Status::Failed, std::memory_order_relaxed);
                return false;
            }
            m_status.store(Status::Connecting, std::memory_order_relaxed);
            log("joining %s:%u ...", m_config.address.c_str(), m_config.port);
        }
        return true;
    }

    uint16_t Runtime::localPort() const { return m_session.localPort(); }

    size_t Runtime::puppetCount() const { return m_puppets.size(); }

    void Runtime::stop()
    {
        m_session.close();
        m_status.store(Status::Off, std::memory_order_relaxed);
        log("left");
    }

    // ---- memory helpers (every address is documented: coop_addrs.h) -------------------------------------------------

    uint32_t Runtime::rd32(const uint8_t *ram, uint32_t a) { uint32_t v; std::memcpy(&v, ram + (a & kRamMask), 4); return v; }
    uint16_t Runtime::rd16(const uint8_t *ram, uint32_t a) { uint16_t v; std::memcpy(&v, ram + (a & kRamMask), 2); return v; }
    uint8_t Runtime::rd8(const uint8_t *ram, uint32_t a) { return ram[a & kRamMask]; }
    float Runtime::rdf(const uint8_t *ram, uint32_t a) { float v; std::memcpy(&v, ram + (a & kRamMask), 4); return v; }
    void Runtime::wr32(uint8_t *ram, uint32_t a, uint32_t v) { std::memcpy(ram + (a & kRamMask), &v, 4); }
    void Runtime::wr16(uint8_t *ram, uint32_t a, uint16_t v) { std::memcpy(ram + (a & kRamMask), &v, 2); }
    void Runtime::wrf(uint8_t *ram, uint32_t a, float v) { std::memcpy(ram + (a & kRamMask), &v, 4); }
    void Runtime::wr8(uint8_t *ram, uint32_t a, uint8_t v) { ram[(a & kRamMask)] = v; }

    uint32_t Runtime::poolOf(const uint8_t *ram, uint32_t poolPtr, uint32_t &entries, uint32_t &flags, uint32_t &size)
    {
        entries = flags = size = 0;
        const uint32_t pool = rd32(ram, poolPtr);
        if (!pool)
            return 0;
        entries = rd32(ram, pool);
        flags = rd32(ram, pool + 4);
        size = rd32(ram, pool + 8);
        if (!entries || !flags || size == 0 || size > 4096)
            return 0;
        return pool;
    }

    bool Runtime::handleToEntity(const uint8_t *ram, uint32_t poolPtr, uint32_t entrySize, uint16_t handle, uint32_t &entity)
    {
        entity = 0;
        uint32_t entries, flags, size;
        if (!poolOf(ram, poolPtr, entries, flags, size))
            return false;
        const uint32_t slot = handle >> 8;
        if (slot >= size || (rd8(ram, flags + slot) & 0x80) || (rd8(ram, flags + slot) & 0x7F) != (handle & 0xFF))
            return false;
        entity = entries + slot * entrySize;
        return true;
    }

    uint16_t Runtime::entityToHandle(const uint8_t *ram, uint32_t poolPtr, uint32_t entrySize, uint32_t entity)
    {
        uint32_t entries, flags, size;
        if (!poolOf(ram, poolPtr, entries, flags, size) || entity < entries)
            return 0;
        const uint32_t at = entity - entries;
        if (at % entrySize != 0)
            return 0;
        const uint32_t slot = at / entrySize;
        if (slot >= size || (rd8(ram, flags + slot) & 0x80))
            return 0;
        return static_cast<uint16_t>((slot << 8) | (rd8(ram, flags + slot) & 0x7F));
    }

    bool Runtime::inGame(const uint8_t *ram) const
    {
        return rd32(ram, kScriptSpacePtr) != 0 && rd32(ram, kPlayerPed) != 0;
    }

    uint32_t Runtime::playerPed(const uint8_t *ram) const { return rd32(ram, kPlayerPed); }

    // Turning an entity: rotate its right and forward rows in the xy plane (GTA's heading is atan2(-fx, fy)
    // degrees, north = +y, counter-clockwise; the rotation keeps the matrix orthonormal whatever the game's axes).
    // The pose a remote thing is given in the game: position and heading, and its move speed (m/s / 50 = the game's
    // units) so that the game's own walk / run animation and wheel rolling have a speed to go by. A position the game
    // could choke on (NaN, outside the map) is never written: VCCoop's crash reports have an entity with a bad matrix
    // filed into a world sector outside the grid, which corrupts the collision lists and crashes far from the cause.
    void Runtime::writePose(uint8_t *ram, uint32_t entity, const float pos[3], float heading, const float vel[3])
    {
        if (!entity || !sanePosition(pos))
            return;
        wrf(ram, entity + kEntMatrixPos, pos[0]);
        wrf(ram, entity + kEntMatrixPos + 4, pos[1]);
        wrf(ram, entity + kEntMatrixPos + 8, pos[2]);
        writeHeading(ram, entity, heading);
        if (vel && sanePosition(vel))
        {
            wrf(ram, entity + kEntMoveSpeed, vel[0] / 50.0f);
            wrf(ram, entity + kEntMoveSpeed + 4, vel[1] / 50.0f);
            wrf(ram, entity + kEntMoveSpeed + 8, vel[2] / 50.0f);
        }
    }

    bool Runtime::sampleTrack(const InterpTrack &track, const ClockSync &clock, int delayMs, bool linear, Snap &out) const
    {
        if (!clock.have || track.count == 0)
            return false;
        return track.sample(clock.toSender(nowMs()) - static_cast<uint32_t>(delayMs), linear, out);
    }

    // The other player's pose for this frame: between the two states around "110 ms ago" (the track), else - states
    // from a build without the sender's clock, or none yet - the old pull toward the newest one.
    void Runtime::advanceRemote(uint8_t *)
    {
        if (!m_remote)
            return;
        RemotePlayer &r = *m_remote;
        Snap o;
        if (sampleTrack(m_peerTrack, m_peerClock, kInterpDelayMs, m_peerState.vehicleNetId == 0, o) &&
            sanePosition(o.pos))
        {
            std::memcpy(r.pos, o.pos, sizeof r.pos);
            std::memcpy(r.vel, o.vel, sizeof r.vel);
            r.heading = o.heading;
        }
        else
        {
            smooth(r.pos, r.heading, m_peerState.pos, m_peerState.heading, m_lastDt);
            r.vel[0] = r.vel[1] = r.vel[2] = 0.0f;
        }
    }

    // A car the script made but the pool does not show (yet): look again for a few frames before calling it lost.
    void Runtime::runLateChecks(uint8_t *ram)
    {
        for (auto it = m_lateChecks.begin(); it != m_lateChecks.end();)
        {
            uint32_t entity = 0;
            if (handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, it->handle, entity))
            {
                log("the %s appeared %d frame(s) late (handle %04X)", it->what, 6 - it->frames, it->handle);
                auto onHandle = it->onHandle;
                const uint16_t handle = it->handle;
                it = m_lateChecks.erase(it);
                if (onHandle)
                    onHandle(ram, handle);
                continue;
            }
            if (--it->frames <= 0)
            {
                log("the %s did not appear (handle %04X, looked for 6 frames): giving up on it for now", it->what,
                    it->handle);
                auto onFail = it->onFail;
                it = m_lateChecks.erase(it);
                if (onFail)
                    onFail();
                continue;
            }
            ++it;
        }
    }

    void Runtime::writeHeading(uint8_t *ram, uint32_t e, float heading)
    {
        const float fx = rdf(ram, e + kEntMatrixForward), fy = rdf(ram, e + kEntMatrixForward + 4);
        if (!std::isfinite(fx) || !std::isfinite(fy) || (fx == 0.0f && fy == 0.0f))
            return;
        float d = heading - headingOf(fx, fy);
        while (d > 180.0f)
            d -= 360.0f;
        while (d < -180.0f)
            d += 360.0f;
        const float r = d * 0.0174532925f, c = std::cos(r), s = std::sin(r);
        for (uint32_t row : {kEntMatrixRight, kEntMatrixForward})
        {
            const float x = rdf(ram, e + row), y = rdf(ram, e + row + 4);
            if (!std::isfinite(x) || !std::isfinite(y))
                return;
            wrf(ram, e + row, x * c - y * s);
            wrf(ram, e + row + 4, x * s + y * c);
        }
    }

    // The cutscene opcodes, out of the game's own handler table (0x4BEAF0, 8-byte entries {s16, u16 valid, u32
    // handler}, game-internals.md 11b; the handlers are known from the docs - coop_addrs.h). The game is the
    // authority; no guessed constants. Entries may point at a thunk that jumps to the real function (the real run's
    // table does - the plain comparison found nothing), so the stub is followed first. When it is still not found,
    // the scan is retried a couple of times (the hooks learn the same three numbers from the running game and
    // override this scan either way - coop_game_hooks.cpp).
    void Runtime::findCutsceneOpcodes(const uint8_t *ram)
    {
        ++m_scanAttempts;
        // an entry's handler is compared against the three known functions: directly (a real function), and then
        // through a thunk (a stub that jumps to the real one - the real run's table only matched that way). A match
        // stores the entry's own number: the opcode index.
        uint16_t *const slots[3] = {&m_cutscene.load, &m_cutscene.start, &m_cutscene.clear};
        auto whichOf = [&](uint32_t handler) -> int {
            if (handler < 0x00100000u || handler >= 0x00480000u)
                return -1; // not the game's code segment
            if (handler == kFnCutsceneLoad)
                return 0;
            if (handler == kFnCutsceneStart)
                return 1;
            if (handler == kFnCutsceneClear)
                return 2;
            return -1;
        };
        for (uint32_t i = 0; i < kOpcodeCount; ++i)
        {
            const uint32_t entry = kOpcodeTable + i * 8u;
            if (rd16(ram, entry + 2) == 0)
                continue;
            const uint32_t raw = rd32(ram, entry + 4);
            if (raw < 0x00100000u || raw >= 0x02000000u)
                continue; // not EE RAM the game's code could live in
            int which = whichOf(raw);
            if (which < 0) // not a direct hit: is the entry a stub, and does its target hit?
            {
                const uint32_t thunked = thunkTarget(ram, raw);
                which = thunked ? whichOf(thunked) : -1;
            }
            if (which >= 0 && *slots[which] == 0)
                *slots[which] = static_cast<uint16_t>(i);
        }
        if (m_cutscene.found())
        {
            log("cutscene opcodes, read from the handler table: LOAD 0x%04X START 0x%04X CLEAR 0x%04X", m_cutscene.load,
                m_cutscene.start, m_cutscene.clear);
            m_scanNextAt = -1.0;
            m_cutsceneOpsSent = false; // the guest is told the numbers (its own story never runs one to learn from)
        }
        else if (m_scanAttempts < 3)
        {
            m_scanNextAt = m_lastNow + 2.0;
            log("the cutscene opcodes were not found in the handler table (attempt %d of 3, load %04X start %04X "
                "clear %04X): looking again in a moment",
                m_scanAttempts, m_cutscene.load, m_cutscene.start, m_cutscene.clear);
        }
        else
        {
            m_scanNextAt = -1.0;
            log("the cutscene opcodes were not found in the handler table (load %04X start %04X clear %04X): the "
                "hooks read them from the running game instead, or cutscene sync stays off",
                m_cutscene.load, m_cutscene.start, m_cutscene.clear);
        }
    }

    // The hooks (inside the game's own cutscene commands, coop_game_hooks.cpp) report what actually ran: the game
    // itself is the authority, and this overrides the handler-table scan.
    void Runtime::noteCutsceneOpcode(int which, uint16_t number)
    {
        if (number == 0)
            return;
        uint16_t *at = which == 0 ? &m_cutscene.load : which == 1 ? &m_cutscene.start : &m_cutscene.clear;
        const bool wasFound = m_cutscene.found();
        if (*at == number)
            return;
        *at = number;
        if (!wasFound && m_cutscene.found())
        {
            log("cutscene commands learned from the game itself: LOAD 0x%04X START 0x%04X CLEAR 0x%04X", m_cutscene.load,
                m_cutscene.start, m_cutscene.clear);
            m_scanNextAt = -1.0; // no more scanning: the running game answered
        }
        m_cutsceneOpsSent = false; // (re)sent while connected, hostFrame
    }

    // The guest's own story never runs a cutscene to learn the command numbers from: the host shares its own.
    void Runtime::sendCutsceneOps()
    {
        if (!m_host || m_cutsceneOpsSent || !m_cutscene.found() || m_session.state() != Session::State::Connected)
            return;
        CutsceneOps ops{m_cutscene.load, m_cutscene.start, m_cutscene.clear};
        std::vector<uint8_t> bytes;
        encode(bytes, ops);
        if (m_session.sendReliable(bytes.data(), bytes.size(), m_lastNow))
        {
            m_cutsceneOpsSent = true;
            log("the cutscene command numbers were told to the guest (LOAD 0x%04X START 0x%04X CLEAR 0x%04X)",
                m_cutscene.load, m_cutscene.start, m_cutscene.clear);
        }
    }

    // The game's own removal paths (game-internals.md 12): a ped fades out (its ProcessControl destroys it), a
    // vehicle is flagged for the world's remove pass.
    void Runtime::removeEntity(uint8_t *ram, uint32_t entity, bool isVehicle)
    {
        if (!entity)
            return;
        if (isVehicle)
        {
            const uint32_t high = rd32(ram, entity + kEntFlags + 4);
            wr32(ram, entity + kEntFlags + 4, high | 1u); // bit 32 of the 64-bit flags: bRemoveFromWorld
        }
        else
        {
            const uint32_t high = rd32(ram, entity + kPedFlags + 4);
            wr32(ram, entity + kPedFlags + 4, high | 0x80000000u); // bit 63: bFadeOut
        }
    }

    // The ped a create script made, found in the world instead of in the script's locals. The script's own health
    // mark (SET_CHAR_HEALTH 99, written right after CREATE_CHAR) is what says "ours": a ped the game happened to
    // put at the same spot wears its own health, never this one. Model 0 is a legal look (the player's own), so
    // the model must match too - and the mark with it, since a model 0 ped is the player themselves.
    uint16_t Runtime::findMarkedPed(const uint8_t *ram, uint16_t model, const float pos[3]) const
    {
        uint32_t entries, flags, size;
        if (!poolOf(ram, kPedPoolPtr, entries, flags, size))
            return 0;
        for (uint32_t slot = 0; slot < size; ++slot)
        {
            if (rd8(ram, flags + slot) & 0x80)
                continue; // free
            const uint32_t entity = entries + slot * kPedPoolEntrySize;
            if (rd16(ram, entity + kEntModel) != model)
                continue;
            const float p[3] = {rdf(ram, entity + kEntMatrixPos), rdf(ram, entity + kEntMatrixPos + 4),
                                rdf(ram, entity + kEntMatrixPos + 8)};
            if (!finiteVec(p) || dist2D2(p, pos) > 2.0f * 2.0f)
                continue; // not the spot we asked the ped for
            if (std::fabs(rdf(ram, entity + kPedHealth) - 99.0f) > 0.5f)
                continue; // not the mark
            return entityToHandle(ram, kPedPoolPtr, kPedPoolEntrySize, entity);
        }
        return 0;
    }

    // ---- scripts and models ----------------------------------------------------------------------------------------

    uint32_t Runtime::runScript(uint8_t *ram, const Scm &code)
    {
        if (!m_hooks.startScript || rd32(ram, kScriptSpacePtr) == 0)
            return 0;
        const std::vector<uint8_t> bytes = code.finished();
        return m_hooks.startScript(bytes.data(), bytes.size(), "coop");
    }

    void Runtime::runScripts(uint8_t *ram)
    {
        for (auto it = m_pending.begin(); it != m_pending.end();)
        {
            // The game took the slot back: the script ran, but its locals were re-initialised by whoever holds the
            // slot now - never read them. (The real run did exactly this on the host: the create's slot went to the
            // game's 'id106' and the co-op read a zero handle where a ped had been made.)
            const bool lost = it->slot != 0 && m_hooks.slotLost && m_hooks.slotLost(it->slot);
            if (it->slot == 0 || lost || !m_hooks.scriptActive || !m_hooks.scriptActive(it->slot))
            {
                if (lost)
                {
                    log("the game took one of our script slots back before its result was read: looking in the world");
                    if (it->onLost)
                        it->onLost(ram);
                }
                else
                {
                    uint32_t locals[8] = {};
                    if (it->slot)
                        std::memcpy(locals, ram + ((it->slot + kScriptLocals) & kRamMask), sizeof locals);
                    if (it->onDone)
                        it->onDone(ram, locals);
                }
                if (m_remoteSlot == it->slot)
                    m_remoteSlot = 0;
                if (m_probeSlot == it->slot)
                    m_probeSlot = 0;
                it = m_pending.erase(it);
                continue;
            }
            if (m_lastNow - it->started > 30.0) // a pause swallowed it
            {
                if (m_hooks.cancelScript)
                    m_hooks.cancelScript(it->slot);
                if (it->onLost)
                    it->onLost(ram);
                if (m_remoteSlot == it->slot)
                    m_remoteSlot = 0;
                if (m_probeSlot == it->slot)
                    m_probeSlot = 0;
                log("a script did not end within 30 s: dropped");
                it = m_pending.erase(it);
                continue;
            }
            ++it;
        }
        // the models we asked for
        for (auto it = m_modelWaits.begin(); it != m_modelWaits.end();)
        {
            const uint16_t model = it->first;
            if (modelLoaded(ram, model))
            {
                if (m_pendRemoteModel == model)
                {
                    // the outfit is in. The other player is already on screen in a look that was here (ours, or
                    // the proven ped): re-make their ped in the outfit now - only a look change, never a gap.
                    m_pendRemoteModel = 0;
                    if (m_remote && m_remoteSlot == 0)
                    {
                        if (!m_remote->pedHandle)
                        {
                            float pos[3] = {m_peerState.pos[0], m_peerState.pos[1], m_peerState.pos[2]};
                            if (!finiteVec(pos))
                                std::memcpy(pos, m_remote->pos, sizeof pos);
                            m_remoteSlot = createPedPuppet(
                                ram, model, pos, "other player",
                                [this](uint8_t *, uint32_t handle) {
                                    if (m_remote)
                                        m_remote->pedHandle = static_cast<uint16_t>(handle);
                                });
                        }
                        else if (m_remote->pedModelUsed != model)
                        {
                            log("the other player's outfit (ped model %u) is in: re-making their ped in it", model);
                            dropRemotePlayer(ram);
                            m_remote = std::make_unique<RemotePlayer>();
                            std::memcpy(m_remote->pos, m_peerState.pos, sizeof m_remote->pos);
                            m_remote->heading = m_peerState.heading;
                            m_remoteSlot = createPedPuppet(
                                ram, model, m_peerState.pos, "other player",
                                [this](uint8_t *, uint32_t handle) {
                                    if (m_remote)
                                        m_remote->pedHandle = static_cast<uint16_t>(handle);
                                });
                        }
                    }
                }
                it = m_modelWaits.erase(it);
                continue;
            }
            if (m_lastNow - it->second > 30.0)
            {
                log("model %u did not load within 30 s (the streaming memory is busy?): trying again later", model);
                it = m_modelWaits.erase(it);
                blockModel(model);
                if (m_pendRemoteModel == model)
                    m_pendRemoteModel = 0;
                continue;
            }
            ++it;
        }
        for (auto it = m_modelBlocked.begin(); it != m_modelBlocked.end();)
            it = m_lastNow > it->second ? m_modelBlocked.erase(it) : std::next(it);
    }

    bool Runtime::modelLoaded(const uint8_t *ram, uint16_t model) const
    {
        // model 0 is the player's own ped (default.ide: "0, plr, plr, PLAYER1"): it is in memory for as long as the
        // player is, and it is what a guest's "Vic (as you are)" asks us to show them as. Never a model to request.
        if (model == 0)
            return true;
        const uint32_t streaming = rd32(ram, kStreaming);
        const uint32_t infos = streaming ? rd32(ram, streaming + 200) : 0;
        return infos != 0 && rd8(ram, infos + model * 0x18u + 0xC) == 1;
    }

    // Returns whether `model` is loading or loaded now (false: it is blocked, or two others are already loading -
    // the caller must not then wait on it, or it would wait on a wait that is not going on).
    bool Runtime::requestModel(uint8_t *ram, uint16_t model)
    {
        if (model == 0)
            return true; // the player's own model: already here
        if (modelLoaded(ram, model))
            return true; // nothing to wait for: it is here
        if (modelBlocked(model) || m_modelWaits.size() >= 2)
            return false;
        for (const auto &w : m_modelWaits)
            if (w.first == model)
                return true; // already asked for
        Scm code;
        code.op(kOpRequestModel).i(model);
        if (runScript(ram, code))
        {
            m_modelWaits.push_back({model, m_lastNow}); // (LOAD_ALL_MODELS_NOW can hang: 11e)
            return true;
        }
        return false;
    }

    bool Runtime::modelBlocked(uint16_t model) const
    {
        for (const auto &b : m_modelBlocked)
            if (b.first == model && m_lastNow <= b.second)
                return true;
        return false;
    }

    void Runtime::blockModel(uint16_t model) { m_modelBlocked.push_back({model, m_lastNow + 10.0}); }

    // ---- the frame -------------------------------------------------------------------------------------------------

    void Runtime::onGameFrame(uint8_t *ram, double now)
    {
        if (m_config.mode == Mode::Off)
            return;
        m_frameRam = ram; // the session's callbacks (which run inside update()) need it
        m_lastDt = m_lastNow < 0.0 ? 1.0 / 30.0 : std::min(0.25, std::max(0.001, now - m_lastNow));
        m_lastNow = now;
        ++m_tick;
        m_clockRunning = m_clockMs != rd32(ram, kGameTimeMs) || m_clockMs == 0;
        m_clockMs = rd32(ram, kGameTimeMs);
        m_ordersThisFrame = 0;

        pump(now);
        if (m_peerDropped)
        {
            m_peerDropped = false;
            dropRemotePlayer(ram);
            m_pendRemoteModel = 0;
        }
        if (!m_cutsceneScanDone && rd32(ram, kScriptSpacePtr) != 0)
        {
            // the opcode table is the executable's own data: readable as soon as the script engine is up, before
            // the world is - the opening cutscene can be cut before the player exists
            m_cutsceneScanDone = true;
            findCutsceneOpcodes(ram);
        }
        else if (m_cutsceneScanDone && !m_cutscene.found() && m_scanNextAt > 0.0 && now >= m_scanNextAt
                 && rd32(ram, kScriptSpacePtr) != 0)
            findCutsceneOpcodes(ram); // the scan is retried twice; the hooks are the other way to learn them
        noPause(ram);
        bootFlow(ram, now);
        runScripts(ram);
        runLateChecks(ram);
        logger::tick();
        diagLine(ram, now);
        if (m_probeRequested.exchange(false))
            pedProbe(ram);

        tickEnter(ram, now);
        PlayerState state;
        m_selfValid = buildPlayerState(ram, state);
        takeSeat(ram, now); // the seat changes this frame acts on (the freeze, the exit guard's window)
        guardCar(ram);       // ... and the guard's teeth, before the game's next remove pass
        if (m_enterKeyRequested.exchange(false, std::memory_order_relaxed) && m_seatRole == 0 && !m_enterHandle &&
            m_lockedCar)
        {
            uint32_t e = 0;
            const uint32_t ped = playerPed(ram);
            if (ped && handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, m_lockedCar, e))
            {
                const float dx = rdf(ram, e + kEntMatrixPos) - rdf(ram, ped + kEntMatrixPos);
                const float dy = rdf(ram, e + kEntMatrixPos + 4) - rdf(ram, ped + kEntMatrixPos + 4);
                if (dx * dx + dy * dy < 25.0f)
                    passengerSeat(ram, now);
            }
        }
        if (m_passengerRequested.exchange(false, std::memory_order_relaxed))
            passengerSeat(ram, now);
        if (m_selfValid)
            m_selfState = state;
        sendPlayerState(now);
        // the lobby's "Go": the host's launcher waits for this line, then starts the guest's game (host loads first)
        if (!m_readyLogged && m_bootDone && inGame(ram) && playerControllable(ram))
        {
            m_readyLogged = true;
            log("ready: the world is up and the player is in control");
        }
        watchPlayerOutfit(ram);
        writeOutfitsList(ram);
        if (m_host)
            hostFrame(ram, now);
        else
            guestFrame(ram, now);
    }

    void Runtime::pump(double now)
    {
        m_session.update(now);
        const Session::State state = m_session.state();
        if (state != m_lastSessionState)
        {
            m_lastSessionState = state;
            log("session: %s", sessionStateName(state));
        }
        if (m_host || m_giveUpLogged)
            return;
        const Session::State s = m_session.state();
        if (s == Session::State::Failed && !m_everConnected)
        {
            m_giveUpLogged = true;
            log("the join failed: %s", m_session.failReason().c_str());
            s_exitCode.store(10, std::memory_order_relaxed);
            if (m_hooks.requestQuit)
                m_hooks.requestQuit(); // back to the launcher, which says why
        }
    }

    // ---- messages ---------------------------------------------------------------------------------------------------

    void Runtime::onMessage(bool reliable, const uint8_t *data, size_t size)
    {
        (void)reliable;
        if (size == 0)
            return;
        uint8_t *ram = m_frameRam; // the callbacks run inside update(), which is inside onGameFrame
        if (!ram)
            return;
        switch (static_cast<AppMsg>(data[0]))
        {
        case AppMsg::PlayerState:
        {
            PlayerState s;
            Reader r(data + 1, size - 1);
            if (!decode(r, s))
                return;
            bool restarted = false;
            if (!tickAccepted(s.tick, m_newestPeerTick, restarted))
            {
                ++m_staleDropped; // arrived after a newer one
                return;
            }
            if (restarted)
            {
                ++m_tickRestarts;
                log("the other player's frame counter started over (tick %u after %u): their game restarted - their "
                    "track starts afresh",
                    s.tick, m_newestPeerTick);
                m_peerClock = ClockSync{};
                m_peerTrack.clear();
            }
            m_newestPeerTick = s.tick;
            m_peerState = s;
            ++m_statesReceived;
            m_peerClock.sample(s.sentMs, nowMs());
            {
                Snap n;
                n.t = s.sentMs;
                std::memcpy(n.pos, s.pos, sizeof n.pos);
                std::memcpy(n.vel, s.vel, sizeof n.vel);
                n.heading = s.heading;
                if (sanePosition(n.pos))
                    m_peerTrack.push(n);
            }
            if (!m_firstPeerStateLogged)
            {
                m_firstPeerStateLogged = true;
                log("the other player's state arrived (tick %u, at %.0f, %.0f, %.0f, model %u)", s.tick, s.pos[0],
                    s.pos[1], s.pos[2], s.pedModel);
            }
            break;
        }
        case AppMsg::Snapshot:
        {
            if (m_host)
                return;
            Snapshot s;
            Reader r(data + 1, size - 1);
            if (!decode(r, s))
                return;
            bool restarted = false;
            if (!tickAccepted(s.tick, m_newestSnapshotTick, restarted))
            {
                ++m_staleDropped;
                return;
            }
            if (restarted)
            {
                ++m_tickRestarts;
                log("the host's frame counter started over (tick %u after %u): its game restarted or reloaded", s.tick,
                    m_newestSnapshotTick);
                m_hostClock = ClockSync{};
                for (Puppet &p : m_puppets)
                    p.track.clear();
            }
            m_newestSnapshotTick = s.tick;
            ++m_snapshotsReceived;
            m_hostClock.sample(s.sentMs, nowMs());
            m_lastSnapshot = std::move(s);
            m_guestHealth = static_cast<float>(m_lastSnapshot.guestHealth);
            if (!m_firstSnapshotLogged)
            {
                m_firstSnapshotLogged = true;
                log("the host's first snapshot arrived (%u entities, clock %u min)", 
                    static_cast<unsigned>(m_lastSnapshot.entities.size()), m_lastSnapshot.clockMinutes);
            }
            for (Puppet &p : m_puppets)
                ++p.misses; // two snapshots without a mention and it goes (a handle's generation change too)
            for (const EntityRecord &e : m_lastSnapshot.entities)
                if (Puppet *p = findPuppet(e.netId))
                {
                    std::memcpy(p->target, e.pos, sizeof p->target);
                    p->targetHeading = e.heading;
                    p->misses = 0;
                    Snap n;
                    n.t = m_lastSnapshot.sentMs;
                    std::memcpy(n.pos, e.pos, sizeof n.pos);
                    std::memcpy(n.vel, e.vel, sizeof n.vel);
                    n.heading = e.heading;
                    if (sanePosition(n.pos))
                        p->track.push(n);
                }
            break;
        }
        case AppMsg::CutsceneStart:
        {
            if (m_host)
                return;
            CutsceneStart c;
            Reader r(data + 1, size - 1);
            if (!decode(r, c))
                return;
            m_cutsceneActive = true;
            log("the host's cutscene '%s' begins", c.name.c_str());
            playCutscene(ram, c.name);
            break;
        }
        case AppMsg::CutsceneEnd:
            if (m_host)
                return;
            m_cutsceneActive = false;
            endCutscene(ram);
            log("the host's cutscene is over");
            break;
        case AppMsg::CutsceneOps:
        {
            if (m_host)
                return;
            CutsceneOps ops;
            Reader r(data + 1, size - 1);
            if (!decode(r, ops) || !ops.load || !ops.start || !ops.clear)
                return;
            m_cutscene.load = ops.load;
            m_cutscene.start = ops.start;
            m_cutscene.clear = ops.clear;
            log("the host's cutscene command numbers (LOAD 0x%04X START 0x%04X CLEAR 0x%04X)", ops.load, ops.start,
                ops.clear);
            break;
        }
        case AppMsg::ShotEvent:
        {
            if (!m_host)
                return;
            ShotEvent shot;
            Reader r(data + 1, size - 1);
            if (!decode(r, shot) || shot.tick < m_newestShotTick)
                return;
            m_newestShotTick = shot.tick;
            applyShot(ram, shot);
            break;
        }
        case AppMsg::ObjectiveText:
        {
            if (m_host)
                return;
            TextEvent t;
            Reader r(data + 1, size - 1);
            if (!decode(r, t) || t.opcode == 0)
                return;
            runMissionText(ram, t);
            break;
        }
        case AppMsg::Resync:
            if (!m_host)
            {
                log("the host's world was rebuilt (a save load, a death): starting over");
                resync(ram);
            }
            break;
        default:
            break;
        }
    }

    // ---- the player, as the other side sees it ----------------------------------------------------------------------

    bool Runtime::buildPlayerState(const uint8_t *ram, PlayerState &out)
    {
        const uint32_t ped = playerPed(ram);
        if (!ped || rd32(ram, kScriptSpacePtr) == 0)
            return false;
        out = {};
        out.tick = m_tick;
        out.pedModel = rd16(ram, ped + kEntModel);
        const uint32_t veh = rd32(ram, ped + kPedVehicle);
        // The seat (update 8): 0x37 is the driver. The state is NOTHING else identifiable while a vehicle is
        // attached, so the passenger is told from OUR OWN passenger-seat warp (m_passengerWarpAt): the game's own
        // enter animation (a driver walking to the door) reports as on foot exactly as it did before this update,
        // and whoever held a seat last frame keeps it through the door animations - so the other side's ghost
        // never hops seats mid-exit.
        int role = 0;
        if (veh != 0)
        {
            const uint32_t st = rd32(ram, ped + kPedState);
            if (st == 0x37)
                role = 1;
            else if (m_seatRole == 1 || m_seatRole == 2)
                role = m_seatRole;
            else if (m_lastNow - m_passengerWarpAt < 2.0)
                role = 2;
        }
        m_seatRole = role;
        m_seatCarHandle = 0;
        m_seatCarNetId = 0;
        const bool driving = role == 1, riding = role == 2;
        const uint32_t body = (driving || riding) ? veh : ped;
        out.pos[0] = rdf(ram, body + kEntMatrixPos);
        out.pos[1] = rdf(ram, body + kEntMatrixPos + 4);
        out.pos[2] = rdf(ram, body + kEntMatrixPos + 8);
        out.heading = headingOf(rdf(ram, body + kEntMatrixForward), rdf(ram, body + kEntMatrixForward + 4));
        if (!finiteVec(out.pos))
            return false;
        for (int i = 0; i < 3; ++i) // the move speed is per 1/50 s: x 50 = m/s (game-internals.md 12)
        {
            const float v = rdf(ram, body + kEntMoveSpeed + 4u * static_cast<uint32_t>(i)) * 50.0f;
            out.vel[i] = (v == v && std::fabs(v) < 120.0f) ? v : 0.0f;
        }
        out.area = static_cast<uint8_t>(rd32(ram, kCurrArea) & 0xFFu);
        if (driving || riding)
        {
            if (riding)
                out.flags |= 0x20; // riding as a passenger (bit 5)
            out.vehicleModel = rd16(ram, veh + kEntModel);
            const uint16_t handle = entityToHandle(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, veh);
            m_seatCarHandle = handle;
            if (m_host)
            {
                m_drivingHandle = handle;
                out.vehicleNetId = handle;
            }
            else
            {
                // One of the host's cars (we echo its netId back: they hand us the wheel / keep the seat), or their own
                // - which we can NAME when it is the car they themselves reported driving (the ghost car our side made
                // of it): then the host seats our ghost in its real car, and no duplicate of it is made.
                const Puppet *p = findPuppetByHandle(handle, 2);
                if (p)
                    out.vehicleNetId = p->netId;
                else if (m_peerState.vehicleNetId != 0 && m_peerState.vehicleNetId != kOwnCarNetId
                         && m_remote && m_remote->vehHandle == handle)
                    out.vehicleNetId = m_peerState.vehicleNetId; // the host's own car, named by their own report
                else
                    out.vehicleNetId = kOwnCarNetId;
                m_seatCarNetId = out.vehicleNetId;
                if (driving)
                {
                    m_drivingHandle = handle;
                    m_drivingNetId = out.vehicleNetId; // (the guest's own netId space: bit 15 for cars too)
                }
                else
                    m_drivingNetId = 0; // a passenger: the car stays the host's to move
            }
        }
        else
        {
            m_drivingNetId = 0;
            m_drivingHandle = 0;
        }
        out.health = static_cast<uint8_t>(std::max(0.0f, std::min(100.0f, rdf(ram, ped + kPedHealth))));
        out.wantedLevel = rd8(ram, kWantedGlobal);
        const uint32_t state = rd32(ram, ped + kPedState);
        if (state == 0x39 || state == 0x3A)
            out.flags |= 0x10; // dead
        for (uint32_t slot = 1; slot < 10; ++slot)
        {
            const uint32_t w = ped + kPedWeapons + slot * 0x1Cu;
            const uint32_t type = rd32(ram, w);
            if (type)
                out.weapon = static_cast<uint8_t>(type);
            if (rd32(ram, w + 4) == 1)
                out.flags |= 0x2; // shooting
        }
        return true;
    }

    void Runtime::sendPlayerState(double now)
    {
        if (m_session.state() != Session::State::Connected || !m_selfValid)
            return;
        // ~30 Hz (VCCoop and sa-coop alike), and at once when what the other side animates changes (a shot, a car)
        const bool changed = m_selfState.flags != m_lastSentFlags || m_selfState.vehicleNetId != m_lastSentVeh;
        if (m_lastState >= 0.0 && now - m_lastState < (changed ? 0.008 : 0.033))
            return;
        if (!finiteVec(m_selfState.pos))
            return;
        m_lastState = now;
        m_lastSentFlags = m_selfState.flags;
        m_lastSentVeh = m_selfState.vehicleNetId;
        m_selfState.sentMs = static_cast<uint32_t>(now * 1000.0);
        std::vector<uint8_t> bytes;
        encode(bytes, m_selfState);
        m_session.sendUnreliable(bytes.data(), bytes.size(), now);
    }

    // The weapon's state 0 -> 1: a shot left the barrel (game-internals.md 12c: CWeapon::Fire's instant-hit path).
    // Only the guest reports shots: the host's world owns the peds and deals the damage.
    void Runtime::checkShot(const uint8_t *ram)
    {
        if (m_host || m_session.state() != Session::State::Connected)
            return;
        const uint32_t ped = playerPed(ram);
        if (!ped)
            return;
        for (uint32_t slot = 1; slot < 10; ++slot)
        {
            const uint32_t w = ped + kPedWeapons + slot * 0x1Cu;
            const uint32_t was = m_weaponState[slot];
            const uint32_t is = rd32(ram, w + 4);
            m_weaponState[slot] = is;
            if (was != 0 || is != 1 || m_lastNow - m_lastShotAt < 0.05)
                continue;
            m_lastShotAt = m_lastNow;
            const uint32_t veh = rd32(ram, ped + kPedVehicle);
            const uint32_t body = veh != 0 && rd32(ram, ped + kPedState) == 0x37 ? veh : ped;
            ShotEvent shot;
            shot.tick = m_tick;
            shot.origin[0] = rdf(ram, body + kEntMatrixPos);
            shot.origin[1] = rdf(ram, body + kEntMatrixPos + 4);
            shot.origin[2] = rdf(ram, body + kEntMatrixPos + 8) + 1.0f;
            const uint32_t cam = kCamera + 0x70u + (rd8(ram, kCamera + 0x50) % 3u) * kCameraCcamSize;
            float dir[3] = {rdf(ram, cam + kCamFront), rdf(ram, cam + kCamFront + 4), rdf(ram, cam + kCamFront + 8)};
            const float len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
            if (len < 0.01f || !finiteVec(dir))
                continue;
            shot.dir[0] = dir[0] / len;
            shot.dir[1] = dir[1] / len;
            shot.dir[2] = dir[2] / len;
            shot.weapon = static_cast<uint8_t>(rd32(ram, w));
            std::vector<uint8_t> bytes;
            encode(bytes, shot);
            m_session.sendReliable(bytes.data(), bytes.size(), m_lastNow); // a lost shot is a miss the player never made
            log("shot sent: weapon %u from (%.0f, %.0f, %.0f)", shot.weapon, shot.origin[0], shot.origin[1],
                shot.origin[2]);
        }
    }

    // ---- mission text (update 8) ---------------------------------------------------------------------------------------

    // A text command ran in our VM (the hooks in coop_game_hooks.cpp saw it): the host queues it for the guest. This
    // is called from inside the game (the opcode handler, the game thread), so it only fills the queue - the frame
    // kick sends it. Guests drop everything: their own VM re-runs the host's commands, and re-forwarding those would
    // bounce between the two for ever.
    void Runtime::noteMissionText(uint16_t opcode, const char *key, const int32_t *args, uint8_t count,
                                  uint8_t floatMask)
    {
        if (!m_host || opcode == 0)
            return;
        if (m_textQueue.size() >= 8)
            return; // a frame that printed more than eight lines keeps its place in the queue
        TextEvent t;
        t.opcode = opcode;
        if (key)
        {
            for (size_t i = 0; i < 8 && key[i]; ++i)
                t.key[i] = key[i];
            t.key[8] = 0;
        }
        t.count = std::min<uint8_t>(count, static_cast<uint8_t>(kMaxTextArgs));
        t.floatMask = floatMask;
        for (size_t i = 0; i < t.count; ++i)
            t.args[i] = args[i];
        // an exact repeat of the one still in the queue does not go in twice
        for (const TextEvent &q : m_textQueue)
            if (q.opcode == t.opcode && q.count == t.count && q.floatMask == t.floatMask
                && std::memcmp(q.key, t.key, sizeof t.key) == 0
                && std::memcmp(q.args, t.args, sizeof t.args) == 0)
                return;
        m_textQueue.push_back(t);
    }

    // The frame kick's half (host): what the hooks queued goes out, reliable. An exact repeat is held back for a
    // moment - a mission's WAIT loop re-prints its objective every pass, and the guest's own copy stays up the
    // same way - then sent again (the re-print resets the guest's timer, as it does the host's own).
    void Runtime::sendMissionText(double now)
    {
        if (m_textQueue.empty())
            return;
        if (m_session.state() != Session::State::Connected)
        {
            m_textQueue.clear(); // nobody to send to: forget them (the guest's screen shows what prints next)
            return;
        }
        std::vector<TextEvent> out;
        for (const TextEvent &t : m_textQueue)
        {
            const bool same = m_lastText.opcode == t.opcode && m_lastText.count == t.count
                              && m_lastText.floatMask == t.floatMask
                              && std::memcmp(m_lastText.key, t.key, sizeof t.key) == 0
                              && std::memcmp(m_lastText.args, t.args, sizeof t.args) == 0;
            if (same && now - m_lastTextAt < 1.2)
                continue; // the same line twice in a moment: the guest's copy is still up
            out.push_back(t);
        }
        m_textQueue.clear();
        for (const TextEvent &t : out)
        {
            std::vector<uint8_t> bytes;
            encode(bytes, t);
            if (m_session.sendReliable(bytes.data(), bytes.size(), now))
            {
                m_lastText = t;
                m_lastTextAt = now;
            }
        }
    }

    // The guest's half: re-run the command on our own VM, with its key, numbers and style - our own game turns the
    // key into the text (both run the same disc), so nothing about the text itself travels the wire.
    void Runtime::runMissionText(uint8_t *ram, const TextEvent &t)
    {
        if (!rd32(ram, kScriptSpacePtr))
            return; // the VM is not up (the world is still loading): the next message lands when it is
        Scm code;
        code.op(t.opcode);
        if (t.key[0])
            code.str(t.key);
        for (size_t i = 0; i < t.count; ++i)
        {
            if (t.floatMask & (1u << i))
            {
                float f;
                std::memcpy(&f, &t.args[i], sizeof f);
                code.f(f);
            }
            else
                code.i(t.args[i]);
        }
        if (runScript(ram, code))
            m_lastText = t; // (a refused script: the line is lost - the host's repeats bring it back)
    }

    // ---- puppets: entities created by scripts, moved by matrix writes ------------------------------------------------

    Runtime::Puppet *Runtime::findPuppet(uint16_t netId)
    {
        for (Puppet &p : m_puppets)
            if (p.netId == netId)
                return &p;
        return nullptr;
    }

    Runtime::Puppet *Runtime::findPuppetByHandle(uint16_t handle, uint8_t kind)
    {
        if (handle == 0)
            return nullptr;
        for (Puppet &p : m_puppets)
            if (p.handle == handle && p.kind == kind)
                return &p;
        return nullptr;
    }

    // CREATE_CHAR's two leading arguments are (ped type, model) as in the GTA III-era line, or the other way round
    // - unknown for VCS (game-internals.md 11h shows "22 22"). One probe settles it, made with the player's own model
    // 0 (always in memory): (22, 0) makes a model 0 ped if the order is (type, model), a model 22 ped if it is
    // (model, type). Whichever comes out, the order is known and the probe ped is faded out. The probe carries the
    // health mark, so its answer is found in the world even when the game took its slot back before the handle was
    // read (the real run lost the probe's answer exactly that way).
    void Runtime::probeCharOrder(uint8_t *ram)
    {
        if (m_charOrder != 0 || m_probeSlot != 0 || !m_hooks.startScript)
            return;
        const uint32_t ped = playerPed(ram);
        if (!ped)
            return;
        const float pos[3] = {rdf(ram, ped + kEntMatrixPos), rdf(ram, ped + kEntMatrixPos + 4) + 3.0f,
                              rdf(ram, ped + kEntMatrixPos + 8)};
        Scm code;
        code.op(kOpCreateChar).i(22).i(0);
        code.f(pos[0]).f(pos[1]).f(pos[2]).local(0);
        code.op(kOpSetCharHealth).local(0).i(99); // the mark: the probe ped is ours even without its handle
        const float probePos[3] = {pos[0], pos[1], pos[2]};
        const uint32_t slot = runScript(ram, code);
        if (!slot)
            return;
        m_probeSlot = slot;
        // one answer path for both endings: from the slot's locals while they are ours, else from the world's mark
        auto resolve = [this, probePos](uint8_t *r, uint16_t handle) {
            m_probeSlot = 0;
            uint32_t entity = 0;
            if (handle && handleToEntity(r, kPedPoolPtr, kPedPoolEntrySize, handle, entity)
                && std::fabs(rdf(r, entity + kPedHealth) - 99.0f) <= 0.5f)
            {
                // the probe's own answer, read from its slot while it was still ours
            }
            else
            {
                // no answer in the slot (the create failed, or the slot went to the game): the world has it
                handle = findMarkedPed(r, 0, probePos);                    // (type, model): a model 0 ped
                if (!handle)
                    handle = findMarkedPed(r, kFallbackPedModel, probePos); // (model, type): a model 22 ped
                if (handle)
                    handleToEntity(r, kPedPoolPtr, kPedPoolEntrySize, handle, entity);
            }
            if (!entity)
            {
                m_charOrder = 1; // the GTA III-era order, the one the trainer's "22 22" ran with
                log("CREATE_CHAR's argument order was not probed (no ped came out): using (type, model)");
                return;
            }
            const uint16_t got = rd16(r, entity + kEntModel);
            m_charOrder = got == 0 ? 1 : 2;
            log("CREATE_CHAR takes (%s): the probe with (22, 0) made a model %u ped",
                m_charOrder == 1 ? "type, model" : "model, type", got);
            removeEntity(r, entity, false);
        };
        m_pending.push_back({slot, m_lastNow,
                             [resolve](uint8_t *r, const uint32_t *locals) { resolve(r, static_cast<uint16_t>(locals[0])); },
                             [resolve](uint8_t *r) { resolve(r, 0); }});
    }

    // Returns the script slot (0: refused - the caller's own state retries next frame). The create carries the
    // health mark, so it is found in the world when the game took its slot back before the handle was read; the
    // handler runs exactly once, calling onHandle with the ped's handle or onFail when there is no ped to show.
    uint32_t Runtime::createPedPuppet(uint8_t *ram, uint16_t model, const float pos[3], const char *what,
                                      const std::function<void(uint8_t *, uint32_t)> &onHandle,
                                      const std::function<void()> &onFail)
    {
        if (m_charOrder == 0)
            m_charOrder = 1;
        Scm code;
        if (m_charOrder == 1)
            code.op(kOpCreateChar).i(22).i(model);
        else
            code.op(kOpCreateChar).i(model).i(22);
        code.f(pos[0]).f(pos[1]).f(pos[2]).local(0);
        if (model != 0)
            code.op(kOpMarkModelUnneeded).i(model); // (never the player's own model: it is in use)
        code.op(kOpSetCharHealth).local(0).i(99);   // the mark: ours is found again without its slot
        const float createPos[3] = {pos[0], pos[1], pos[2]};
        const uint32_t slot = runScript(ram, code);
        if (!slot)
        {
            if (onFail)
                onFail();
            return 0;
        }
        auto resolve = [this, model, what, createPos, onHandle, onFail](uint8_t *r, uint16_t handle) {
            uint32_t entity = 0;
            if (handle && handleToEntity(r, kPedPoolPtr, kPedPoolEntrySize, handle, entity)
                && std::fabs(rdf(r, entity + kPedHealth) - 99.0f) <= 0.5f)
            {
                // the handle is ours and still points at our marked ped
            }
            else
            {
                entity = 0;
                handle = findMarkedPed(r, model, createPos); // the slot went to the game: the world has the ped
                if (handle)
                    handleToEntity(r, kPedPoolPtr, kPedPoolEntrySize, handle, entity);
            }
            if (!entity)
            {
                log("the %s did not appear (handle %04X)", what, handle);
                if (onFail)
                    onFail();
                return;
            }
            const uint16_t got = rd16(r, entity + kEntModel);
            if (m_charOrder == 1 && got != model)
            {
                m_charOrder = 2;
                log("CREATE_CHAR takes (model, type) in this game: re-ordered from now on (the probe made a model %u ped)",
                    got);
                removeEntity(r, entity, false);
                if (onFail)
                    onFail();
                return;
            }
            onHandle(r, handle);
        };
        m_pending.push_back({slot, m_lastNow,
                             [resolve](uint8_t *r, const uint32_t *locals) { resolve(r, static_cast<uint16_t>(locals[0])); },
                             [resolve](uint8_t *r) { resolve(r, 0); }}); // the slot went to the game: look in the world
        return slot;
    }

    // The car puppet: same shape as the ped's, but no world mark to recover it by (a car the game made at the same
    // spot would be taken for ours) - when the slot or the create is lost, onFail says so and the caller goes again.
    void Runtime::createVehiclePuppet(uint8_t *ram, uint16_t model, const float pos[3], float heading, const char *what,
                                      const std::function<void(uint8_t *, uint32_t)> &onHandle,
                                      const std::function<void()> &onFail)
    {
        Scm code;
        code.op(kOpCreateCar).i(model).f(pos[0]).f(pos[1]).f(pos[2]).local(0); // (model, x, y, z, out: 12)
        code.op(kOpSetCarHeading).local(0).f(heading);
        code.op(kOpSetCarStatus).local(0).i(3);       // parked: our traffic is not driven
        code.op(kOpFreezeCarPosition).local(0).b(true); // we move it ourselves, from the snapshots
        code.op(kOpMarkModelUnneeded).i(model);
        // NOT marked "no longer needed": that turns the car into an ambient one, which the game's own cleanup removes
        // within a frame or two when it is unoccupied and not yet seen - every puppet car of update 5 vanished that
        // way ("the puppet car did not appear (handle 0A01)" for each of them). A mission-owned car stays until WE
        // remove it (removeEntity, when the host stops sending it).
        const uint32_t slot = runScript(ram, code);
        if (!slot)
        {
            if (onFail)
                onFail();
            return;
        }
        auto resolve = [this, what, onHandle, onFail](uint8_t *r, uint16_t handle) {
            uint32_t entity = 0;
            if (handle == 0)
            {
                log("the %s did not appear (the script returned no handle)", what);
                if (onFail)
                    onFail();
                return;
            }
            if (!handleToEntity(r, kVehiclePoolPtr, kVehiclePoolEntrySize, handle, entity))
            {
                // a handle but no entity in the pool (yet): look again for a few frames before calling it lost
                m_lateChecks.push_back({handle, 6, what, onHandle, onFail});
                return;
            }
            onHandle(r, handle);
        };
        m_pending.push_back({slot, m_lastNow,
                             [resolve](uint8_t *r, const uint32_t *locals) { resolve(r, static_cast<uint16_t>(locals[0])); },
                             [resolve](uint8_t *r) { resolve(r, 0); }});
    }

    // ---- the other player, as a ped (and a vehicle) in our world ----------------------------------------------------

    void Runtime::ensureRemotePlayer(uint8_t *ram, double now)
    {
        if (m_session.state() != Session::State::Connected || !inGame(ram))
            return;
        if (!m_remote)
        {
            m_remote = std::make_unique<RemotePlayer>();
            std::memcpy(m_remote->pos, m_peerState.pos, sizeof m_remote->pos);
            m_remote->heading = m_peerState.heading;
            if (!sanePos(m_remote->pos))
                standBesideUs(ram, m_remote->pos); // their state is not here yet (or is the origin): beside us
        }
        if (m_charOrder == 0)
        {
            probeCharOrder(ram); // one create settles CREATE_CHAR's argument order; the ped is faded out
            if (m_charOrder == 0)
                return; // the probe is in flight: the next frame makes the other player
        }

        // What they look like: the outfit they chose (0: "Vic as you are"), else what they are wearing. Model 0 is
        // the player's own ped and a perfectly good look - it is what a default Vic is, and it is in memory.
        uint16_t wanted = m_peer.outfit;
        if (wanted == 0)
            wanted = m_peerState.pedModel;
        const uint16_t localModel = rd16(ram, playerPed(ram) + kEntModel);

        // A ped is already on screen: only a change of look re-makes it, and only when the new look is here.
        if (m_remote->pedHandle)
        {
            if (wanted == m_remote->pedModelUsed)
                return;
            if (!modelLoaded(ram, wanted))
            {
                requestModel(ram, wanted); // it will re-make them when it is in (runScripts)
                return;
            }
            log("the other player's look changed (model %u): re-creating their ped", wanted);
            dropRemotePlayer(ram);
            m_remote = std::make_unique<RemotePlayer>();
            std::memcpy(m_remote->pos, m_peerState.pos, sizeof m_remote->pos);
            m_remote->heading = m_peerState.heading;
            if (!sanePos(m_remote->pos))
                standBesideUs(ram, m_remote->pos);
        }

        if (m_remoteSlot != 0 || m_pendRemoteModel != 0 || now < m_remoteRetryAt)
            return; // a create is in flight, a model is loading, or a recent attempt failed

        // Show them NOW in a look that is here - ours, which is loaded for as long as the player is - and let the
        // outfit stream in behind it. The first version waited for the outfit and, with a model that would not come
        // (the default Vic is model 0, which the old code took for "no model"), never made the ped at all: two games,
        // two cities, nobody visible. The look is upgraded as soon as it is in.
        uint16_t createModel = wanted;
        if (!modelLoaded(ram, createModel))
        {
            if (requestModel(ram, createModel))
                m_pendRemoteModel = createModel; // runScripts re-makes the ped when it is in
            else if (now - m_remoteCreateLoggedAt >= 5.0)
            {
                m_remoteCreateLoggedAt = now;
                log("the other player's outfit (model %u) is not here yet: showing them in our own look (model %u)",
                    createModel, localModel);
            }
            createModel = localModel;
        }
        if (!modelLoaded(ram, createModel))
            createModel = kFallbackPedModel; // (the local look is always loaded; this is the last resort)
        if (m_remoteCreateFails >= 3 && createModel != kFallbackPedModel)
        {
            // three creates in a row did not come out: the proven ped shows instead, so they are never invisible
            log("the other player's ped did not appear three times (model %u): showing the proven ped 22", createModel);
            createModel = kFallbackPedModel;
        }
        m_remote->pedModelUsed = createModel;

        float pos[3] = {m_peerState.pos[0], m_peerState.pos[1], m_peerState.pos[2]};
        if (!sanePos(pos))
            standBesideUs(ram, pos); // beside our player for now
        m_remoteSlot = createPedPuppet(ram, createModel, pos, "other player",
                                       [this, createModel](uint8_t *, uint32_t handle) {
                                           if (m_remote)
                                           {
                                               m_remote->pedHandle = static_cast<uint16_t>(handle);
                                               if (handle)
                                                   m_remoteCreateFails = 0;
                                           }
                                       },
                                       [this] {
                                           ++m_remoteCreateFails;
                                           m_remoteRetryAt = m_lastNow + 1.0;
                                       });
        if (m_remoteSlot == 0)
        {
            m_remoteRetryAt = now + 0.5; // the VM had no slot: try again in half a second, not next frame
            if (now - m_remoteCreateLoggedAt >= 5.0)
            {
                m_remoteCreateLoggedAt = now;
                log("the script VM refused the other player's ped (no free slot?): retrying");
            }
            return;
        }
        if (now - m_remoteCreateLoggedAt >= 5.0)
        {
            m_remoteCreateLoggedAt = now;
            log("showing '%s' as ped model %u%s", m_peer.name.c_str(), createModel,
                createModel == wanted ? "" : " (their outfit streams in behind it)");
        }
    }

    // A spot beside our own player (2 m north of it): where the other player's ped stands until their state is real.
    void Runtime::standBesideUs(const uint8_t *ram, float out[3]) const
    {
        const uint32_t ped = playerPed(ram);
        if (!ped)
        {
            out[0] = out[1] = out[2] = 0.0f;
            return;
        }
        out[0] = rdf(ram, ped + kEntMatrixPos);
        out[1] = rdf(ram, ped + kEntMatrixPos + 4) + 2.0f;
        out[2] = rdf(ram, ped + kEntMatrixPos + 8);
    }

    void Runtime::updateRemotePlayer(uint8_t *ram, double now)
    {
        if (!m_remote)
            return;
        RemotePlayer &r = *m_remote;
        if (m_newestPeerTick != 0 && sanePos(m_peerState.pos))
            advanceRemote(ram); // r.pos / r.heading / r.vel for this frame (every write below uses them)

        uint32_t pedEntity = 0;
        if (r.pedHandle && !handleToEntity(ram, kPedPoolPtr, kPedPoolEntrySize, r.pedHandle, pedEntity))
        {
            log("the other player's ped is gone (our world's fire?): re-creating it");
            r.pedHandle = 0;
            r.warpedIn = false;
            r.vehHandle = 0;
            r.vehIsRemoteEntity = false;
            r.gait = Gait{};
            r.enterAt = r.leaveAt = -1.0;
            return;
        }
        if (pedEntity)
        {
            // a puppet the host's world killed: the guest is told (the snapshot's health), and a moment later the
            // puppet is made again - a dead ped would keep the guest "dead" for ever (it follows the puppet's health)
            const uint32_t st = rd32(ram, pedEntity + kPedState);
            if (st == 0x39 || st == 0x3A || rdf(ram, pedEntity + kPedHealth) <= 0.0f)
            {
                if (m_remoteDeadSince < 0.0)
                    m_remoteDeadSince = now;
                else if (now - m_remoteDeadSince >= 3.0)
                {
                    log("the other player's ped died in our world: making it again");
                    removeEntity(ram, pedEntity, false);
                    r.pedHandle = 0;
                    r.warpedIn = false;
                    m_remoteDeadSince = -1.0;
                    return;
                }
            }
            else
                m_remoteDeadSince = -1.0;
        }
        if (pedEntity && m_newestPeerTick != 0 && !sanePos(m_peerState.pos))
        {
            // the guest's ped is not placed yet (the origin) or fell under the map: the puppet stays where it is,
            // beside us, until their state is a real place (their own side re-drops them at ours)
            if (!sanePos(r.pos))
                standBesideUs(ram, r.pos);
            wrf(ram, pedEntity + kEntMatrixPos, r.pos[0]);
            wrf(ram, pedEntity + kEntMatrixPos + 4, r.pos[1]);
            wrf(ram, pedEntity + kEntMatrixPos + 8, r.pos[2]);
        }
        else if (pedEntity && m_newestPeerTick != 0 && m_peerState.vehicleNetId == 0 && !(m_peerState.flags & 0x10) &&
                 !r.warpedIn && r.enterAt < 0.0)
        {
            // on foot: walked / run by the game itself, so it animates (a seat or a door animation owns the pose)
            animatePed(ram, r.pedHandle, pedEntity, r.gait, r.pos, r.heading, r.vel);
            const float speed2D = std::sqrt(r.vel[0] * r.vel[0] + r.vel[1] * r.vel[1]);
            driveAnimState(ram, now, r.pedHandle, r.running, r.animGroupApplied, speed2D);
        }

        // show the guest's gun in hand for the host
        if (pedEntity && r.pedHandle && m_peerState.weapon != 0)
        {
            const uint32_t st = rd32(ram, pedEntity + kPedState);
            if (st != 0x39 && st != 0x3A)
                wr32(ram, pedEntity + kPedWeapons, static_cast<uint32_t>(m_peerState.weapon));
        }

        // their vehicle. On the host: either one of OUR cars (they drive it: we move it; they ride in it: whoever
        // drives it does) or their own. On the guest: a car our side already shows - the one WE drive with them in
        // it is one of our puppets, named by their report - or a ghost car of our own making for theirs.
        const bool wantsVeh = m_newestPeerTick != 0 && m_peerState.vehicleNetId != 0 && m_peerState.vehicleModel != 0;
        bool peerPassenger = m_newestPeerTick != 0 && (m_peerState.flags & 0x20) != 0;
        uint16_t remoteEntityHandle = 0; // host: one of our entities they are in
        if (m_host && m_peerState.vehicleNetId != 0 && m_peerState.vehicleNetId != kOwnCarNetId)
        {
            const uint16_t raw = static_cast<uint16_t>(m_peerState.vehicleNetId & ~kVehicleNetIdBit);
            uint32_t e = 0;
            if (handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, raw, e))
                remoteEntityHandle = raw;
        }
        uint16_t carHandle = remoteEntityHandle; // the car their ped sits in (a ghost car below joins this)
        if (!carHandle && wantsVeh && !m_host)
        {
            // their report names one of the host's cars by its raw pool handle; our puppet of it (bit 15 set) is
            // the same car - that is how the host rides along in the car the guest drives
            uint16_t key = m_peerState.vehicleNetId;
            if (key != kOwnCarNetId && !(key & kVehicleNetIdBit))
                key = static_cast<uint16_t>(key | kVehicleNetIdBit);
            if (const Puppet *theirs = findPuppet(key); theirs && theirs->handle)
                carHandle = theirs->handle;
        }

        // the wheel has one owner. Ours, if we sit at it: the host's game never lets a report move that car (it
        // shook, with the host stuck in it); a guest who dragged into the host's seat is moved across.
        const uint16_t theirCar = r.vehHandle ? r.vehHandle : carHandle;
        if (wantsVeh && !peerPassenger && m_seatRole == 1 && theirCar && m_seatCarHandle == theirCar)
        {
            if (m_host)
                peerPassenger = true;
            else if (now - m_lastBounceAt >= 1.0)
            {
                uint32_t e = 0;
                if (handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, theirCar, e))
                {
                    Scm code;
                    code.op(kOpWarpCharFromCarToCoord).player().f(rdf(ram, e + kEntMatrixPos) + 2.5f)
                        .f(rdf(ram, e + kEntMatrixPos + 4)).f(rdf(ram, e + kEntMatrixPos + 8));
                    code.op(kOpWarpCharIntoCarAsPassenger).player().i(static_cast<int32_t>(theirCar)).i(0);
                    if (runScript(ram, code))
                    {
                        m_lastBounceAt = m_passengerWarpAt = now;
                        m_seatRole = m_wheelRole = 2;
                        m_drivingNetId = 0;
                        log("that wheel is the host's: moved to the passenger seat");
                    }
                }
            }
        }
        if (wantsVeh)
            r.leaveAt = -1.0;
        lockPeerCar(ram, now, wantsVeh && !peerPassenger && theirCar != m_enterHandle && r.enterAt < 0.0 ? theirCar : 0);

        if (wantsVeh && carHandle && r.vehHandle && r.vehHandle != carHandle)
        {
            uint32_t e = 0;
            if (handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, r.vehHandle, e))
                removeEntity(ram, e, true); // they switched to a car our side already shows: our ghost of it goes
            r.vehHandle = 0;
            r.warpedIn = false;
        }
        if (wantsVeh && remoteEntityHandle)
        {
            r.vehIsRemoteEntity = true;
            uint32_t e = 0;
            if (!peerPassenger && handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, remoteEntityHandle, e))
                writePose(ram, e, r.pos, r.heading, r.vel); // they drive it: it follows their report
        }
        else if (wantsVeh)
        {
            r.vehIsRemoteEntity = false;
            uint16_t target = carHandle;
            if (!target)
            {
                if (!r.vehHandle)
                {
                    if (!modelLoaded(ram, m_peerState.vehicleModel))
                    {
                        requestModel(ram, m_peerState.vehicleModel);
                        return;
                    }
                    createVehiclePuppet(ram, m_peerState.vehicleModel, r.pos, r.heading, "other player's car",
                                        [this](uint8_t *, uint32_t handle) {
                                            if (m_remote)
                                                m_remote->vehHandle = static_cast<uint16_t>(handle);
                                        });
                    return; // one thing at a time; next frames move it
                }
                target = r.vehHandle;
            }
            uint32_t vehEntity = 0;
            if (r.vehHandle && handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, r.vehHandle, vehEntity)
                && target == r.vehHandle && !(m_seatRole == 1 && m_seatCarHandle == r.vehHandle))
                writePose(ram, vehEntity, r.pos, r.heading, r.vel); // the car we already show moves with the snapshots
        }
        else if ((r.vehHandle || r.vehIsRemoteEntity) && !(r.warpedIn && pedEntity))
        {
            // they got out: our puppet car fades, the ped stands where they are
            if (r.vehHandle)
            {
                uint32_t vehEntity = 0;
                if (handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, r.vehHandle, vehEntity))
                    removeEntity(ram, vehEntity, true);
                r.vehHandle = 0;
            }
            r.vehIsRemoteEntity = false;
        }

        // the ped in, and out of, the vehicle. A passenger (bit 5) takes the passenger seat - the driver takes the
        // wheel, as before; a change between the two while they stay in the car re-seats the ghost.
        const uint16_t seatCar = r.vehHandle ? r.vehHandle : carHandle;
        const uint32_t pedVeh = pedEntity ? rd32(ram, pedEntity + kPedVehicle) : 0;
        if (!wantsVeh && !r.warpedIn)
            r.enterAt = -1.0;
        if (pedEntity && wantsVeh && seatCar && (!r.warpedIn || r.warpedAsPassenger != peerPassenger))
        {
            uint32_t car = 0;
            if (!handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, seatCar, car))
                return;
            const float dx = rdf(ram, car + kEntMatrixPos) - rdf(ram, pedEntity + kEntMatrixPos);
            const float dy = rdf(ram, car + kEntMatrixPos + 4) - rdf(ram, pedEntity + kEntMatrixPos + 4);
            const float speed = carSpeed(ram, car);
            if (r.enterAt >= 0.0 && pedVeh == car)
            {
                r.warpedIn = true;
                r.warpedAsPassenger = peerPassenger;
                r.seatHandle = seatCar;
                r.enterAt = -1.0;
            }
            else if (!r.warpedIn && r.enterAt < 0.0 && dx * dx + dy * dy < 36.0f && speed < 1.5f)
            {
                Scm code; // they got in on their screen: walk to the door and get in on ours
                code.op(kOpLockCarDoors).i(static_cast<int32_t>(seatCar)).i(1);
                code.op(peerPassenger ? kOpSetCharObjEnterPassenger : kOpSetCharObjEnterDriver)
                    .i(r.pedHandle).i(static_cast<int32_t>(seatCar));
                if (runScript(ram, code))
                {
                    r.enterAt = now;
                    r.gait.mode = 0;
                }
            }
            else if (r.enterAt < 0.0 || now - r.enterAt > 4.0 || speed > 3.0f)
            {
                Scm code;
                if (peerPassenger)
                    code.op(kOpWarpCharIntoCarAsPassenger).i(r.pedHandle).i(static_cast<int32_t>(seatCar)).i(0);
                else
                    code.op(kOpWarpCharIntoCar).i(r.pedHandle).i(static_cast<int32_t>(seatCar));
                if (runScript(ram, code))
                {
                    r.warpedIn = true;
                    r.warpedAsPassenger = peerPassenger;
                    r.seatHandle = seatCar;
                    r.enterAt = -1.0;
                }
            }
        }
        else if (pedEntity && !wantsVeh && r.warpedIn)
        {
            uint32_t car = 0;
            const bool there = handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, r.seatHandle, car);
            if (r.leaveAt >= 0.0 && pedVeh == 0)
            {
                r.warpedIn = r.warpedAsPassenger = false;
                r.leaveAt = -1.0;
            }
            else if (r.leaveAt < 0.0 && there && pedVeh == car && carSpeed(ram, car) < 3.0f)
            {
                Scm code;
                code.op(kOpSetCharObjLeaveCar).i(r.pedHandle).i(static_cast<int32_t>(r.seatHandle));
                if (runScript(ram, code))
                {
                    r.leaveAt = now;
                    r.gait.mode = 0;
                }
            }
            else if (r.leaveAt < 0.0 || now - r.leaveAt > 3.0)
            {
                // Out beside where they stand, not on the spot itself: a ghost warped out onto the car it sat in
                // takes the game's collision damage.
                const float rad = r.heading * 0.0174532925f;
                const float out[3] = {r.pos[0] + std::cos(rad) * 2.5f, r.pos[1] + std::sin(rad) * 2.5f, r.pos[2]};
                Scm code;
                code.op(kOpWarpCharFromCarToCoord).i(r.pedHandle).f(out[0]).f(out[1]).f(out[2]);
                if (runScript(ram, code))
                {
                    r.warpedIn = r.warpedAsPassenger = false;
                    r.leaveAt = -1.0;
                }
            }
        }
    }

    void Runtime::dropRemotePlayer(uint8_t *ram)
    {
        if (!m_remote)
            return;
        RemotePlayer &r = *m_remote;
        uint32_t entity = 0;
        if (r.pedHandle && handleToEntity(ram, kPedPoolPtr, kPedPoolEntrySize, r.pedHandle, entity))
            removeEntity(ram, entity, false);
        if (r.vehHandle && handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, r.vehHandle, entity))
            removeEntity(ram, entity, true);
        m_remote.reset();
    }

    // ---- host only ---------------------------------------------------------------------------------------------------

    void Runtime::hostFrame(uint8_t *ram, double now)
    {
        sendCutsceneOps(); // the guest learns the cutscene commands from us (its own story never runs one)
        sendMissionText(now); // ... and the mission text: what the hooks queued while our game ran its scripts
        if (m_session.state() == Session::State::Connected && inGame(ram))
        {
            ensureRemotePlayer(ram, now);
            if (m_cutsceneActive)
            {
                // parked: the cutscene is the host's to show, the guest's ghost stands still where it was
            }
            else
                updateRemotePlayer(ram, now);
        }
        sendSnapshot(ram, now);
        watchCutscene(ram);
        watchWorldReset(ram, now);
    }

    void Runtime::sendSnapshot(const uint8_t *ram, double now)
    {
        if (m_session.state() != Session::State::Connected || !inGame(ram))
            return;
        if (m_lastSnapshotAt >= 0.0 && now - m_lastSnapshotAt < 0.1) // ~10 Hz
            return;
        m_lastSnapshotAt = now;

        Snapshot snap;
        snap.tick = m_tick;
        snap.sentMs = static_cast<uint32_t>(now * 1000.0);
        snap.clockMinutes = static_cast<uint16_t>(rd8(ram, kClockHours) * 60u + rd8(ram, kClockHours + 1));
        if (m_remote && m_remote->pedHandle)
        {
            uint32_t entity = 0;
            if (handleToEntity(ram, kPedPoolPtr, kPedPoolEntrySize, m_remote->pedHandle, entity))
            {
                float health = rdf(ram, entity + kPedHealth);
                // the guest heals locally (hospital / ambulance): their report goes up, so bring the host's copy up
                // with it. Host-inflicted damage (applyShot) still lowers this ped's health, so the guest keeps
                // taking damage from the host's world even after healing.
                if (m_peerState.health > health + 0.5f)
                {
                    wrf(const_cast<uint8_t*>(ram), entity + kPedHealth, static_cast<float>(m_peerState.health));
                    health = static_cast<float>(m_peerState.health);
                }
                snap.guestHealth = static_cast<uint8_t>(std::max(0.0f, std::min(100.0f, health)));
            }
        }

        const uint32_t player = playerPed(ram);
        const uint16_t guestPed = m_remote ? m_remote->pedHandle : 0;
        // The car the guest sits in, driving it or riding (bit 15 off: our own handle of it). The car we merely
        // RIDE in keeps flowing to the guest when they sit in that same car: their copy of a car of ours is a
        // puppet that lives off these records, two snapshots without one remove it, and a removed car takes its
        // occupants with it - the guest held the wheel, we climbed in beside them, and the old "our own car"
        // skip starved the car out from under them: they died in the driver's seat the moment we sat down
        // (update 10; the log on the other side called it "died leaving the car").
        const uint16_t guestIn = m_peerState.vehicleNetId != kOwnCarNetId
                                     ? static_cast<uint16_t>(m_peerState.vehicleNetId & ~kVehicleNetIdBit)
                                     : 0;
        const uint16_t ghostVeh = (m_remote && m_remote->vehHandle) ? m_remote->vehHandle : 0; // our copy of their car
        const float *from = m_selfState.pos;
        std::vector<std::pair<EntityRecord, float>> candidates;
        auto walk = [&](uint32_t poolPtr, uint32_t entrySize, uint8_t kind) {
            uint32_t entries, flags, size;
            if (!poolOf(ram, poolPtr, entries, flags, size))
                return;
            for (uint32_t slot = 0; slot < size; ++slot)
            {
                if (rd8(ram, flags + slot) & 0x80)
                    continue; // free
                const uint32_t entity = entries + slot * entrySize;
                const uint16_t handle = static_cast<uint16_t>((slot << 8) | (rd8(ram, flags + slot) & 0x7F));
                if (entity == player)
                    continue; // our player: PlayerState's
                if (rd32(ram, entity + kEntFlags + 4) & 1u)
                    continue; // already on its way out
                if (kind == 1)
                {
                    if (handle == guestPed)
                        continue; // the guest's own ghost
                    const uint32_t state = rd32(ram, entity + kPedState);
                    if (state == 0x39 || state == 0x3A)
                        continue; // dying / dead
                    if (rd32(ram, entity + kPedVehicle) != 0)
                        continue; // seated in a car: the car's record is the picture (the ped's own matrix is
                                  // relative then - a record of it would drop a ped at the world's origin)
                }
                else if (handle == ghostVeh
                         || (handle == m_selfState.vehicleNetId
                             && !(m_seatRole == 2 && guestIn != 0 && handle == guestIn)))
                    continue; // our ghost of their car: the guest's own display of it, not traffic; the car we
                              // drive or ride in: PlayerState's business - EXCEPT the one the guest sits in
                              // too (they hold its wheel, or ride beside us): that one is traffic on their
                              // side, and their puppet of it starves without its record
                EntityRecord e;
                e.netId = static_cast<uint16_t>(handle | (kind == 2 ? kVehicleNetIdBit : 0));
                e.kind = kind;
                e.model = rd16(ram, entity + kEntModel);
                e.pos[0] = rdf(ram, entity + kEntMatrixPos);
                e.pos[1] = rdf(ram, entity + kEntMatrixPos + 4);
                e.pos[2] = rdf(ram, entity + kEntMatrixPos + 8);
                e.heading = headingOf(rdf(ram, entity + kEntMatrixForward), rdf(ram, entity + kEntMatrixForward + 4));
                if (!finiteVec(e.pos) || (e.pos[0] == 0.0f && e.pos[1] == 0.0f && e.pos[2] == 0.0f))
                    continue;
                for (int i = 0; i < 3; ++i)
                {
                    const float v = rdf(ram, entity + kEntMoveSpeed + 4u * static_cast<uint32_t>(i)) * 50.0f;
                    e.vel[i] = (v == v && std::fabs(v) < 120.0f) ? v : 0.0f;
                }
                candidates.push_back({e, std::sqrt(dist2D2(e.pos, from))});
            }
        };
        snap.hasWeather = true;
        snap.weatherOld = rd8(ram, kWeatherOld);
        snap.weatherNew = rd8(ram, kWeatherNew);
        const float blend = rdf(ram, kWeatherInterp);
        snap.weatherInterp = static_cast<uint16_t>(std::isfinite(blend) ? std::max(0.0f, std::min(1.0f, blend)) * 65535.0f : 0.0f);
        walk(kPedPoolPtr, kPedPoolEntrySize, 1);
        walk(kVehiclePoolPtr, kVehiclePoolEntrySize, 2);
        snap.entities = pickSnapshot(candidates, m_config.radius, kSnapshotBudget);
        if (m_lastSnapshotLogAt < 0.0 || now - m_lastSnapshotLogAt > 5.0)
        {
            m_lastSnapshotLogAt = now;
            log("snapshot: %u entities sent (guest ped %04X, %u peds / cars around the host)",
                static_cast<unsigned>(snap.entities.size()), m_remote ? m_remote->pedHandle : 0,
                static_cast<unsigned>(candidates.size()));
        }

        // sent even when empty: the guest's world must learn that entities went, and the clock and the guest's
        // health ride on it too (a stale snapshot would keep its puppets alive for ever)
        std::vector<uint8_t> bytes;
        encode(bytes, snap);
        if (bytes.size() <= kMaxPayload)
        {
            m_lastSnapshot = snap;
            m_session.sendUnreliable(bytes.data(), bytes.size(), now);
        }
    }

    void Runtime::watchCutscene(const uint8_t *ram)
    {
        if (m_session.state() != Session::State::Connected)
        {
            m_cutsceneState = 0;
            m_cutsceneActive = false;
            return;
        }
        const uint32_t mgr = rd32(ram, kCutsceneMgrPtr);
        const uint8_t state = mgr ? rd8(ram, mgr + 0x34) : 0; // 0 none, 1 loading, 2 loaded (game-internals 5a)
        if (state != 0 && m_cutsceneState == 0 && m_bootDone) // the boot's own cutscenes are not the story's: not sent
        {
            m_cutsceneActive = true;
            // the name: the load hook read it from the script's arguments (coop_game_hooks.cpp); the manager's own
            // memory is the fallback - it keeps the name to build the audio path from
            std::string name = m_hookedName;
            m_hookedName.clear();
            if (name.empty() && mgr)
            {
                for (uint32_t off = 0; off < 0x80 && name.empty(); off += 4)
                {
                    const uint32_t v = rd32(ram, mgr + off);
                    if (v >= 0x00100000u && v < 0x02000000u)
                        name = tokenAt(ram, v, 8); // a pointer to the name in script space
                }
                for (uint32_t off = 0; off < 0x80 && name.empty(); off += 4)
                    name = tokenAt(ram, mgr + off, 8); // or the name, inline
            }
            CutsceneStart c;
            c.name = name.substr(0, 8);
            c.hostClockMs = m_clockMs;
            std::vector<uint8_t> bytes;
            encode(bytes, c);
            m_session.sendReliable(bytes.data(), bytes.size(), m_lastNow);
            log("cutscene '%s' begins (clock %u ms)%s", c.name.c_str(), c.hostClockMs,
                c.name.empty() ? " - its name was not found: the guest parks instead of playing it" : "");
        }
        else if (state == 0 && m_cutsceneActive) // only after a start went out (not the boot's, which never did)
        {
            m_cutsceneActive = false;
            std::vector<uint8_t> bytes{static_cast<uint8_t>(AppMsg::CutsceneEnd)};
            m_session.sendReliable(bytes.data(), bytes.size(), m_lastNow);
            log("the cutscene is over");
        }
        m_cutsceneState = state;
    }

    void Runtime::applyShot(uint8_t *ram, const ShotEvent &shot) // (ram is const-corrected below: the damage is written)
    {
        if (!finiteVec(shot.origin) || !finiteVec(shot.dir))
            return;
        const uint16_t guestHandle = m_remote ? m_remote->pedHandle : 0;
        uint32_t entries, flags, size;
        if (!poolOf(ram, kPedPoolPtr, entries, flags, size))
            return;
        float centres[256][3];
        uint32_t entities[256];
        size_t count = 0;
        for (uint32_t slot = 0; slot < size && count < 256; ++slot)
        {
            if (rd8(ram, flags + slot) & 0x80)
                continue;
            const uint32_t entity = entries + slot * kPedPoolEntrySize;
            const uint16_t handle = static_cast<uint16_t>((slot << 8) | (rd8(ram, flags + slot) & 0x7F));
            if (handle == guestHandle)
                continue; // not the shooter's own ghost
            const uint32_t state = rd32(ram, entity + kPedState);
            if (state == 0x39 || state == 0x3A)
                continue;
            float pos[3] = {rdf(ram, entity + kEntMatrixPos), rdf(ram, entity + kEntMatrixPos + 4),
                            rdf(ram, entity + kEntMatrixPos + 8) + 0.9f}; // the chest
            if (!finiteVec(pos) || dist2D2(shot.origin, pos) > 130.0f * 130.0f)
                continue;
            std::memcpy(centres[count], pos, sizeof pos);
            entities[count] = entity;
            ++count;
        }
        const int hit = rayHit(shot.origin, shot.dir, centres, count, 0.6f, 120.0f);
        if (hit < 0)
            return;
        const float health = rdf(ram, entities[hit] + kPedHealth);
        const float damage = shotDamage(shot.weapon);
        wrf(ram, entities[hit] + kPedHealth, health - damage);
        log("the guest's shot (weapon %u, %.1f damage) hit a ped: health %.0f -> %.0f", shot.weapon, damage, health,
            health - damage);
    }

    void Runtime::watchWorldReset(const uint8_t *ram, double now)
    {
        if (m_session.state() != Session::State::Connected)
        {
            m_lastPed = playerPed(ram);
            return;
        }
        const uint32_t ped = playerPed(ram);
        if (m_lastPed != 0 && ped != m_lastPed)
        {
            std::vector<uint8_t> bytes{static_cast<uint8_t>(AppMsg::Resync)};
            m_session.sendReliable(bytes.data(), bytes.size(), now);
            log("the world was rebuilt (a save load, a death): the guest starts over");
        }
        m_lastPed = ped;
    }

    // ---- both, every frame -------------------------------------------------------------------------------------------

    // The pause menu does not pause in co-op: CTimer::m_UserPause (game-internals.md 4) is cleared at every frame
    // kick, so the world runs while the menu is up - the host can browse the save list with the city alive behind
    // it, and nobody's pause ever freezes the other player. The byte only: m_UserPause is a flag (0 or 1); the code
    // pause (0x4CD11C), the game's own for cutscenes and loads, is not touched.
    void Runtime::noPause(uint8_t *ram)
    {
        if (ram[kUserPause & kRamMask] == 0)
            return;
        ram[kUserPause & kRamMask] = 0;
        if (!m_noPauseLogged)
        {
            m_noPauseLogged = true;
            log("the pause menu no longer pauses: the world keeps running while it is up");
        }
    }

    bool Runtime::playerControllable(const uint8_t *ram) const
    {
        const uint32_t ped = playerPed(ram);
        return ped != 0 && rd16(ram, kPad0 + 0x96) == 0;
    }

    // The opening sequence - the flyover, the intro cutscene - is the new-game bootstrap the game always runs
    // (there is no title menu; the frontend menu is the pause menu, game-internals.md 6). In co-op it is cut: while
    // the player does not yet have control, any cutscene the manager starts is CLEARed (the game carries on as a
    // skipped cutscene does). Once the player is in the game, in control, with nothing cinematic loading - held for
    // a second, so the gap between two boot cutscenes does not end the boot early - the boot is over and cutscenes
    // are never touched again: the story's cutscenes are the host's to show.
    void Runtime::bootFlow(uint8_t *ram, double now)
    {
        if (m_bootDone)
            return;
        const uint32_t mgr = rd32(ram, kCutsceneMgrPtr);
        const uint8_t state = mgr ? rd8(ram, mgr + 0x34) : 0;
        if (state != 0)
        {
            m_bootStableSince = -1.0;
            if (m_cutscene.found() && now - m_bootCutAt >= 0.5) // one CLEAR at a time; a frame later it is retried
            {
                m_bootCutAt = now;
                ++m_bootCuts;
                endCutscene(ram);
                if (m_bootCuts == 1)
                    log("the opening cinematic was cut - co-op goes straight to the game");
            }
            else if (m_bootCuts == 0 && !m_cutscene.found())
                log("an opening cinematic is playing and the cutscene commands are unknown here: it plays out");
            if (m_bootCuts > 20)
            {
                m_bootDone = true; // ten seconds of cutting changed nothing: leave it be, the game plays it out
                log("the opening cinematic would not be cut: it plays out");
            }
            return;
        }
        if (inGame(ram) && playerControllable(ram))
        {
            if (m_bootStableSince < 0.0)
                m_bootStableSince = now;
            if (now - m_bootStableSince >= 1.0)
            {
                m_bootDone = true;
                log("the game is the player's (%.0f s, %d opening cutscene(s) cut): cutscenes are untouchable from here",
                    now, m_bootCuts);
            }
        }
        else
            m_bootStableSince = -1.0;
    }

    // The player's own model changes with the outfits (the wardrobe, the story); each one is a ped model the game
    // has proven it can wear. They become the outfit list's entries - the launcher's dropdown - so two players can
    // pick each other's looks. The names are wear numbers, not the game's own (its text table has no ped names).
    void Runtime::watchPlayerOutfit(const uint8_t *ram)
    {
        const uint32_t ped = playerPed(ram);
        if (!ped)
            return;
        const uint16_t model = rd16(ram, ped + kEntModel);
        if (model == 0 || model == m_lastOutfitModel)
            return;
        m_lastOutfitModel = model;
        if (m_wornModels.empty() || m_wornModels.back() != model)
        {
            bool known = false;
            for (uint16_t m : m_wornModels)
                known = known || m == model;
            if (!known)
            {
                m_wornModels.push_back(model);
                if (m_wornModels.size() > 16)
                    m_wornModels.erase(m_wornModels.begin());
                log("the player's look changed (ped model %u): added to the outfit list", model);
            }
        }
    }

    // ---- guest only --------------------------------------------------------------------------------------------------

    void Runtime::guestFrame(uint8_t *ram, double now)
    {
        suspendStory(ram); // from the first frame the script engine is up: the guest's story never starts
        visitorMode(ram, now);
        // the cutscene we are playing: loaded -> started (the manager's +0x34 says when)
        m_cutsceneState = 0;
        if (const uint32_t mgr = rd32(ram, kCutsceneMgrPtr))
            m_cutsceneState = rd8(ram, mgr + 0x34);
        if (m_cutsceneActive && m_cutsceneState == 2 && !m_cutsceneStarted && m_cutscene.found())
        {
            Scm code;
            code.op(m_cutscene.start);
            if (runScript(ram, code))
            {
                m_cutsceneStarted = true;
                log("the cutscene plays");
            }
        }
        if (m_cutsceneState == 0)
            m_cutsceneStarted = false;
        if (m_session.state() == Session::State::Connected && m_visitorArmed)
        {
            ensureRemotePlayer(ram, now);
            updateRemotePlayer(ram, now);
            updatePuppets(ram, now);
        }
        checkShot(ram);
    }

    // The guest's own story must never run. The game boots a new game (the host's save is the host's): its main
    // script starts the intro - the flyover, then the first mission's barracks cutscene - and a visitor that only
    // suspended the story three seconds in was left sitting in that cutscene's texture for ever, because the script
    // that would end it was asleep. So the story is suspended from the first frame the script engine exists, whether
    // or not the host has answered yet, and any cutscene the game starts on its own is cleared until the host's
    // cutscene (m_cutsceneActive, one we were told to play) comes along. The intro's fade is undone with DO_FADE.
    void Runtime::suspendStory(uint8_t *ram)
    {
        if (m_config.mode != Mode::Join)
            return;
        const uint32_t space = rd32(ram, kScriptSpacePtr);
        if (!space)
            return;
        const uint32_t wake = m_clockMs + 60000u;
        for (uint32_t s = rd32(ram, kActiveScripts), n = 0; s && n < 256; s = rd32(ram, s), ++n)
        {
            const uint32_t at = space + rd32(ram, s + kScriptIp);
            if (at >= s + kScriptCodeOffset && at < s + kScriptCodeEnd)
                continue; // ours (the co-op's, the trainer's, the rig's): they keep running
            if (rd8(ram, s + kScriptActive))
                wr32(ram, s + kScriptWake, wake);
        }
        const uint32_t mgr = rd32(ram, kCutsceneMgrPtr);
        const uint8_t state = mgr ? rd8(ram, mgr + 0x34) : 0;
        if (state != 0 && !m_cutsceneActive && m_cutscene.found() && m_lastNow - m_storyCutAt >= 0.5)
        {
            m_storyCutAt = m_lastNow;
            endCutscene(ram); // whatever the intro (or a mission) started before the story was asleep
        }
        if (state == 0 && !m_cutsceneActive && m_storyFadeAt < 0.0 && m_lastNow > 0.5)
        {
            Scm code;
            code.op(kOpDoFade).i(500).i(1); // the intro fades the screen in itself; with its script asleep, we do
            if (runScript(ram, code))
            {
                m_storyFadeAt = m_lastNow;
                log("the intro's fade undone: the guest's world is visible");
            }
        }
    }

    // Brings the local player ped back to life from memory: health 100, the dying / dead state back to "on foot", the
    // flags that make the game remove or fade a ped away cleared. (SET_CHAR_HEALTH alone changes the number and not
    // the state: a ped the game has killed stays down, and with the story asleep nothing else gets it up.)
    void Runtime::revivePlayer(uint8_t *ram)
    {
        const uint32_t ped = playerPed(ram);
        if (!ped)
            return;
        wrf(ram, ped + kPedHealth, 100.0f);
        for (uint32_t off : {kPedState, kPedStatePrev})
        {
            const uint32_t st = rd32(ram, ped + off);
            if (st == 0x39 || st == 0x3A)
                wr32(ram, ped + off, 1); // PEDSTATE on foot
        }
        wr32(ram, ped + kEntFlags + 4, rd32(ram, ped + kEntFlags + 4) & ~1u);        // bRemoveFromWorld (bit 32)
        wr32(ram, ped + kPedFlags + 4, rd32(ram, ped + kPedFlags + 4) & ~0x80000000u); // bFadeOut (bit 63)
    }

    // Revive the local player and drop it next to the host (the visitor block below does the warp the same frame):
    // the F9 key, a respawn after dying, a ped that was never on the map.
    void Runtime::recoverGuest(uint8_t *ram, double now, const char *why)
    {
        m_lastRecoverAt = now;
        m_deadSince = -1.0;
        m_healthIgnoreUntil = now + 3.5; // the host's puppet of us is made again about now: its health is stale
        m_guestHealth = 100.0f;
        revivePlayer(ram);
        Scm code;
        code.op(kOpSetCharHealth).player().i(100);
        code.op(kOpClearWantedLevel).player();
        runScript(ram, code);
        m_warpToPeer = true;
        // the context a log needs: a death a moment after climbing out of a car is a different bug from any other
        char context[120] = "";
        if (m_lastNow - m_leftWheelAt < 8.0)
            std::snprintf(context, sizeof context, "  [left the host's car %.1f s ago - the exit is the suspect; held car %04X]",
                          m_lastNow - m_leftWheelAt, m_heldNetId);
        else if (m_wheelNetId)
            std::snprintf(context, sizeof context, "  [at the wheel of the host's car %04X]", m_wheelNetId);
        log("bringing the player back next to the host (%s)%s", why, context);
    }

    // "Visitor": the game runs as a window onto the host's world. The story's scripts sleep (their wake time is
    // pushed ahead every frame, before the frame's processing runs them), nothing spawns around us, the host owns
    // the clock and our health. Our own scripts - the co-op's, the trainer's, the rig's - keep running: a script
    // whose IP sits inside its slot's own code area is one of ours (game-internals.md 11d).
    void Runtime::visitorMode(uint8_t *ram, double now)
    {
        if (m_config.mode != Mode::Join || m_session.state() != Session::State::Connected)
        {
            m_playerSince = -1.0;
            return;
        }
        const uint32_t ped = playerPed(ram);
        if (!inGame(ram))
        {
            m_playerSince = -1.0;
            return;
        }
        if (m_playerSince < 0.0)
        {
            m_playerSince = now;
            return; // give the game a moment to settle its fades once the world is up
        }
        if (!m_visitorArmed && now - m_playerSince >= 0.5)
        {
            m_visitorArmed = true;
            log("visitor mode on: the story is the host's to drive, our own is asleep");
            if (ped)
                revivePlayer(ram); // the new game's ped may already be "dead" (it stood at the origin, no ground)
            m_warpToPeer = true;
        }
        if (!m_visitorArmed)
            return;

        // the scripts sleep (ours do not: their IP is in their own slot's code)
        const uint32_t space = rd32(ram, kScriptSpacePtr);
        const uint32_t wake = m_clockMs + 60000u;
        for (uint32_t s = rd32(ram, kActiveScripts), n = 0; s && n < 256; s = rd32(ram, s), ++n)
        {
            const uint32_t at = space + rd32(ram, s + kScriptIp);
            if (at >= s + kScriptCodeOffset && at < s + kScriptCodeEnd)
                continue;
            if (rd8(ram, s + kScriptActive))
                wr32(ram, s + kScriptWake, wake);
        }

        // nothing spawns around us (the spawners' own multipliers and caps, 12d: zero means zero)
        // unless the host wants cops to attack the guest: then allow peds to spawn (cops will attack them)
        if (m_newestPeerTick != 0 && m_peerState.wantedLevel == 0)
        {
            wrf(ram, kCarDensity, 0.0f);
            wrf(ram, kPedDensity, 0.0f);
            wr32(ram, kPedCapOutdoors, 0);
            wr32(ram, kPedCapInside, 0);
        }
        else
        {
            // the host wants cops to attack the guest: let peds spawn so cops can attack them
            // (this also means regular peds spawn around the guest, but that's a side effect of allowing cops)
            wrf(ram, kCarDensity, 1.0f);
            wrf(ram, kPedDensity, 1.0f);
            wr32(ram, kPedCapOutdoors, 25);
            wr32(ram, kPedCapInside, 30);
        }

        // sync the wanted level from host to guest (cop spawning depends on it)
        if (m_newestPeerTick != 0)
            wr8(ram, kWantedGlobal, m_peerState.wantedLevel);

        // the host's clock is ours
        if (m_newestSnapshotTick != 0)
        {
            const uint16_t minutes = m_lastSnapshot.clockMinutes;
            ram[kClockHours & kRamMask] = static_cast<uint8_t>(minutes / 60u % 24u);
            ram[(kClockHours + 1) & kRamMask] = static_cast<uint8_t>(minutes % 60u);
        }

        syncSky(ram, now);

        // our controls, unless a cutscene holds them (the host's, or the one we are playing)
        const bool held = m_cutsceneActive || m_cutsceneState != 0;
        wr16(ram, kPad0 + 0x96, held ? 1 : 0);

        // The player we are driving can be broken in ways the host never sees: it was made at the origin where the
        // world has no ground (it fell through and the game killed it), or the game left it in the dying state. A
        // dead ped does not get up from a health write, and the story script that would respawn it is asleep - so
        // it is revived here, from memory, and put next to the host. The F9 key does the same on request.
        const bool teleportAsked = m_teleportRequested.exchange(false, std::memory_order_relaxed);
        if (ped)
        {
            const float here[3] = {rdf(ram, ped + kEntMatrixPos), rdf(ram, ped + kEntMatrixPos + 4),
                                   rdf(ram, ped + kEntMatrixPos + 8)};
            const uint32_t st = rd32(ram, ped + kPedState);
            const bool deadState = st == 0x39 || st == 0x3A;
            const bool lost = !sanePos(here);
            if (teleportAsked)
            {
                if (m_newestPeerTick == 0)
                    log("teleport to the host: its position has not arrived yet");
                else
                    recoverGuest(ram, now, "the teleport key");
            }
            else if (deadState && !lost && now < m_exitGraceUntil && now - m_lastInPlaceReviveAt >= 1.0)
            {
                // The exit grace: the ped died within moments of leaving a car (the removed-car-under-the-ped bug,
                // update 8's guardCar stops the removal; this is the backstop) while the host says we are alive -
                // back on your feet where you stand, no hospital, no warp.
                m_lastInPlaceReviveAt = now;
                revivePlayer(ram);
                log("died leaving the car: revived where we stand (the host says we are alive)");
            }
            else if (m_newestPeerTick != 0 && !held && now - m_lastRecoverAt >= 1.5 && m_deadSince < 0.0 &&
                     (lost || (deadState && m_guestHealth > 0.0f)))
                recoverGuest(ram, now, lost ? "the ped was not on the map" : "the ped was dead and the host says alive");
        }

        // our health is the host's to deal: its world shot at us, and it says how we are
        if (ped && m_newestSnapshotTick != 0 && now > m_healthIgnoreUntil)
        {
            const float local = rdf(ram, ped + kPedHealth);
            if (std::fabs(local - m_guestHealth) > 0.5f)
                wrf(ram, ped + kPedHealth, m_guestHealth);
            if (m_guestHealth <= 0.0f)
            {
                if (m_deadSince < 0.0)
                {
                    log("the host's world finished us: respawning beside it");
                    m_deadSince = now;
                }
            }
        }
        if (m_deadSince > 0.0 && now - m_deadSince >= 2.0)
        {
            m_deadSince = -1.0;
            recoverGuest(ram, now, "respawn after dying");
        }

        // The host's area is ours. CGame::currArea is ONE global for the whole world (0 outdoors, 2 the Fort Baxter
        // barracks ...); an interior's scene only exists while its area is the current one. The old warp always set
        // area 0, so a guest dropped at the coordinates of an interior the host stood in was in the OUTDOOR world
        // there - "inside a texture". So: when the host's area differs from ours, follow it (the same recipe the
        // rig's teleport uses: SET_AREA_VISIBLE, LOAD_SCENE, SET_CHAR_COORDINATES).
        if (m_visitorArmed && m_newestPeerTick != 0 && !m_warpToPeer && !m_cutsceneActive)
        {
            const uint8_t ours = static_cast<uint8_t>(rd32(ram, kCurrArea) & 0xFFu);
            if (m_peerState.area != ours && now - m_lastAreaWarp >= 2.0)
            {
                log("the host is in area %u and we are in area %u: following it (SET_AREA_VISIBLE + LOAD_SCENE)",
                    static_cast<unsigned>(m_peerState.area), static_cast<unsigned>(ours));
                m_warpToPeer = true;
            }
            m_lastPeerArea = m_peerState.area;
        }

        // to the host's side: when we join, after a respawn, after a resync, and into / out of an interior. The flag
        // is cleared only once the script has really started (no free slot this frame: the next frame tries again -
        // before, a refused warp was forgotten and the guest stayed at its own spawn, far from the host).
        if (m_warpToPeer && m_newestPeerTick != 0)
        {
            const float *p = m_peerState.pos;
            const uint32_t area = m_peerState.area;
            Scm code;
            code.op(kOpSetAreaVisible).i(static_cast<int32_t>(area));
            code.op(kOpLoadScene).f(p[0]).f(p[1]).f(p[2] + 20.0f);
            code.op(kOpSetCharCoordinates).player().f(p[0]).f(p[1]).f(p[2]);
            code.op(kOpRestoreCameraJumpcut);
            code.op(kOpDoFade).i(500).i(1); // the intro's fade may still be up: the host's side is shown
            if (sanePos(p) && runScript(ram, code))
            {
                m_warpToPeer = false;
                m_lastAreaWarp = now;
                m_warnedWarpSlot = false;
                log("warped to the host's side (%.0f, %.0f, %.0f) in area %u", p[0], p[1], p[2], area);
            }
            else if (!m_warnedWarpSlot)
            {
                m_warnedWarpSlot = true;
                log("warp to the host: no free script slot (or no position yet) this frame - trying again");
            }
        }
    }

    // The host's traffic, as peds and cars around us: created by scripts (their models load first), moved by
    // matrix writes, faded out by the game when the host stops sending them.
    void Runtime::updatePuppets(uint8_t *ram, double now)
    {
        (void)now;
        for (Puppet &p : m_puppets)
        {
            uint32_t entity = 0;
            if (p.handle)
            {
                if (!handleToEntity(ram, p.kind == 1 ? kPedPoolPtr : kVehiclePoolPtr,
                                    p.kind == 1 ? kPedPoolEntrySize : kVehiclePoolEntrySize, p.handle, entity))
                {
                    log("puppet %04X (a %s) is gone: making it again", p.netId, p.kind == 1 ? "ped" : "car");
                    p.handle = 0; // the game removed it (or the pool recycled the slot)
                    p.gait = Gait{};
                }
                else
                {
                    // drawn a little in the past between two states of the host (peds: linear, cars: Hermite through
                    // positions and velocities); with no track yet, the old pull toward the newest report
                    float vel[3] = {0, 0, 0};
                    Snap o;
                    if (sampleTrack(p.track, m_hostClock, kInterpDelayTrafficMs, p.kind == 1, o) && sanePosition(o.pos))
                    {
                        std::memcpy(p.pos, o.pos, sizeof p.pos);
                        std::memcpy(vel, o.vel, sizeof vel);
                        p.heading = o.heading;
                    }
                    else
                        smooth(p.pos, p.heading, p.target, p.targetHeading, m_lastDt);
                    const bool held = p.netId == m_heldNetId && m_lastNow < m_heldUntil; // a car we just climbed out of
                    if (p.kind == 2 && p.netId != m_drivingNetId && !held) // the car under our own wheel: our hands
                        writePose(ram, entity, p.pos, p.heading, vel);
                    if (p.kind == 1) // a ped: walked / run by the game, so it animates
                    {
                        const uint32_t st = rd32(ram, entity + kPedState);
                        if (st != 0x39 && st != 0x3A)
                        {
                            animatePed(ram, p.handle, entity, p.gait, p.pos, p.heading, vel);
                            const float speed2D = std::sqrt(vel[0] * vel[0] + vel[1] * vel[1]);
                            driveAnimState(ram, now, p.handle, p.running, p.animGroupApplied, speed2D);
                        }
                    }
                    continue;
                }
            }
            if (p.creating)
                continue;

            const EntityRecord *record = nullptr;
            for (const EntityRecord &e : m_lastSnapshot.entities)
                if (e.netId == p.netId)
                {
                    record = &e;
                    break;
                }
            if (!record)
            {
                ++p.misses; // two snapshots without it and it goes (below)
                continue;
            }
            p.misses = 0;
            if (!modelLoaded(ram, record->model))
            {
                requestModel(ram, record->model);
                continue;
            }
            std::memcpy(p.target, record->pos, sizeof p.target);
            p.targetHeading = record->heading;
            std::memcpy(p.pos, record->pos, sizeof p.pos);
            p.heading = record->heading;
            p.creating = true;
            if (p.kind == 1)
                createPedPuppet(ram, record->model, record->pos, "puppet ped", [&p](uint8_t *, uint32_t h) {
                    p.handle = static_cast<uint16_t>(h);
                    p.creating = false;
                }, [&p] { p.creating = false; }); // gone for good: tried again on a later snapshot
            else
                createVehiclePuppet(ram, record->model, record->pos, record->heading, "puppet car", [&p](uint8_t *, uint32_t h) {
                    p.handle = static_cast<uint16_t>(h);
                    p.creating = false;
                }, [&p] { p.creating = false; });
        }

        // entities new to the newest snapshot
        size_t peds = 0, cars = 0;
        for (const Puppet &p : m_puppets)
            if (p.handle)
                p.kind == 1 ? ++peds : ++cars;
        for (const EntityRecord &e : m_lastSnapshot.entities)
        {
            if (e.model == 0 || !finiteVec(e.pos) || findPuppet(e.netId) || e.netId == m_drivingNetId)
                continue;
            if ((e.kind == 1 && peds >= kMaxPedPuppets) || (e.kind == 2 && cars >= kMaxVehiclePuppets))
                continue;
            if (e.kind == 2 && m_remote && m_remote->vehHandle && m_remote->leaveAt >= 0.0)
            {
                uint32_t ghost = 0; // their car turns into traffic as they climb out: not a second one on top of it
                if (handleToEntity(ram, kVehiclePoolPtr, kVehiclePoolEntrySize, m_remote->vehHandle, ghost))
                {
                    const float dx = rdf(ram, ghost + kEntMatrixPos) - e.pos[0];
                    const float dy = rdf(ram, ghost + kEntMatrixPos + 4) - e.pos[1];
                    if (dx * dx + dy * dy < 25.0f)
                        continue;
                }
            }
            Puppet p;
            p.netId = e.netId;
            p.kind = e.kind;
            p.model = e.model;
            std::memcpy(p.target, e.pos, sizeof p.target);
            p.targetHeading = e.heading;
            std::memcpy(p.pos, e.pos, sizeof p.pos);
            p.heading = e.heading;
            {
                Snap n;
                n.t = m_lastSnapshot.sentMs;
                std::memcpy(n.pos, e.pos, sizeof n.pos);
                std::memcpy(n.vel, e.vel, sizeof n.vel);
                n.heading = e.heading;
                if (sanePosition(n.pos))
                    p.track.push(n);
            }
            m_puppets.push_back(p);
            e.kind == 1 ? ++peds : ++cars;
        }

        // entities the host no longer has: two snapshots without them and they fade out
        for (auto it = m_puppets.begin(); it != m_puppets.end();)
        {
            if (it->misses < 2)
            {
                ++it;
                continue;
            }
            // ... except a car WE sit in - at the wheel or riding - and the one we just climbed out of while
            // the exit hold lasts: removing a car removes its occupants (update 8 met that under a climbing
            // ped; update 10's backstop for the seat we hold - the snapshot fix on the host is the front line).
            // The car stands as it is until we are out of it, then fades like anything else.
            if (it->kind == 2
                && ((m_seatRole != 0 && it->handle == m_seatCarHandle) || it->netId == m_drivingNetId
                    || (it->netId == m_heldNetId && m_lastNow < m_heldUntil)))
            {
                it->misses = 0;
                ++it;
                continue;
            }
            if (it->handle)
            {
                uint32_t entity = 0;
                if (handleToEntity(ram, it->kind == 1 ? kPedPoolPtr : kVehiclePoolPtr,
                                   it->kind == 1 ? kPedPoolEntrySize : kVehiclePoolEntrySize, it->handle, entity))
                    removeEntity(ram, entity, it->kind == 2);
            }
            it = m_puppets.erase(it);
        }
        if (m_lastPuppetLogAt < 0.0 || now - m_lastPuppetLogAt > 5.0)
        {
            m_lastPuppetLogAt = now;
            size_t live = 0;
            for (const Puppet &p : m_puppets)
                live += p.handle ? 1u : 0u;
            log("puppets: %zu of %zu on screen (%u in the newest snapshot)", live, m_puppets.size(),
                static_cast<unsigned>(m_lastSnapshot.entities.size()));
        }
    }

    void Runtime::playCutscene(uint8_t *ram, const std::string &name)
    {
        if (name.empty())
        {
            log("the cutscene came without a name: we park instead of playing it");
            return;
        }
        if (!m_cutscene.found())
        {
            log("the cutscene commands are unknown here: we park instead of playing '%s'", name.c_str());
            return;
        }
        if (m_cutsceneState != 0)
            endCutscene(ram); // the last one never ended cleanly
        Scm code;
        code.op(m_cutscene.load).str(name.c_str());
        if (runScript(ram, code))
            log("loading the cutscene '%s'", name.c_str());
        // START goes out from the next frames, once the manager says it is loaded
    }

    void Runtime::endCutscene(uint8_t *ram)
    {
        m_cutsceneStarted = false;
        m_cutsceneState = 0;
        if (!m_cutscene.found())
            return;
        Scm code;
        code.op(m_cutscene.clear);
        if (runScript(ram, code))
            log("cutscene cleared");
    }

    void Runtime::resync(uint8_t *ram)
    {
        for (Puppet &p : m_puppets)
        {
            if (p.handle)
            {
                uint32_t entity = 0;
                if (handleToEntity(ram, p.kind == 1 ? kPedPoolPtr : kVehiclePoolPtr,
                                   p.kind == 1 ? kPedPoolEntrySize : kVehiclePoolEntrySize, p.handle, entity))
                    removeEntity(ram, entity, p.kind == 2);
            }
        }
        m_puppets.clear();
        dropRemotePlayer(ram);
        m_enterHandle = m_lockedCar = 0;
        m_lastSnapshot = Snapshot{};
        m_newestSnapshotTick = 0;
        m_guestHealth = 100.0f;
        m_cutsceneActive = false;
        endCutscene(ram);
        m_warpToPeer = true;
    }

    // The outfit list for the launcher's dropdown (vcs.ini's coop.outfits, a text value): every Vic outfit the game
    // has a player model for (default.ide: 0 and 155..167, coop_outfits.h), plus the other skins worth picking and
    // the looks the player has worn. The launcher has the same built-in list, so the menu is never empty; this adds
    // anything the game itself saw (the model infos give vehicles their names, peds have none to read).
    void Runtime::writeOutfitsList(uint8_t *ram)
    {
        if (!m_hooks.saveOutfits || !inGame(ram))
            return;
        const uint32_t ped = playerPed(ram);
        if (!ped)
            return;
        const uint16_t playerModel = rd16(ram, ped + kEntModel);
        std::string list;
        char pair[64];
        auto add = [&](uint16_t model, const char *name) {
            std::snprintf(pair, sizeof pair, "%s%u:%s", list.empty() ? "" : ",", model, name);
            list += pair;
        };
        add(0, outfitName(0));
        for (const OutfitInfo &o : kVicOutfits)
            if (o.model != 0)
                add(o.model, o.name);
        for (const OutfitInfo &o : kExtraSkins)
            add(o.model, o.name);
        int worn = 0;
        for (uint16_t model : m_wornModels)
        {
            if (model == playerModel || outfitName(model))
                continue; // the current look is "as you are"; the named ones are already there
            ++worn;
            std::snprintf(pair, sizeof pair, ",%u:Worn look %u", model, model);
            list += pair;
        }
        if (list == m_lastOutfitsList)
            return; // unchanged: the launcher already has it
        m_lastOutfitsList = list;
        m_outfitsWritten = true;
        log("%u Vic outfits and %u other skins listed for the launcher",
            static_cast<unsigned>(sizeof(kVicOutfits) / sizeof(kVicOutfits[0])),
            static_cast<unsigned>(sizeof(kExtraSkins) / sizeof(kExtraSkins[0]) + worn));
        m_hooks.saveOutfits(list);
    }
}
