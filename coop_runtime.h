// The co-op at run time: the net session, the host's world broadcast and the guest's "visitor" world, driven once
// per game frame from the frame kick (vcs_overrides.cpp markFrameKick - the game thread, a safe point between
// frames). One instance per process; the host and the guest are the same code with different jobs (docs/COOP.md).
//
//   host: reads its player, its peds and vehicles, sends PlayerState + Snapshot; shows the guest as a ped in the
//         guest's chosen outfit, parks it during cutscenes, applies the guest's shots to its own NPCs, watches its
//         cutscene manager and its world's resets (a save load, a death) and tells the guest.
//   guest: sends PlayerState and shots; runs the game with its scripts suspended and its population off, moves the
//         puppets the host's snapshots describe, plays the cutscene the host plays, and follows the host's clock.
//
// Nothing here includes a game or platform header: game memory is the raw EE RAM buffer (an address is an offset
// into it, coop_addrs.h), and the few things that need the engine (starting a script on its VM) come in as
// `Hooks` - the game side fills them from the rig (coop_game_hooks.cpp), the tests with fakes. Thread model: every
// member is touched on the game thread only (the frame kick), except the atomics for status and the exit code.
#pragma once

#include "coop/coop_config.h"
#include "coop/coop_logic.h"
#include "coop/coop_net.h"
#include "coop/coop_proto.h"
#include "coop/coop_scm.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <string>
#include <vector>

namespace vcs::coop
{
    // What the runtime needs from the engine. All on the game thread, between frames.
    struct Hooks
    {
        // vcs::rig::startCodeScript: run `bytes` (SCM ending in TERMINATE_THIS_SCRIPT, at most 176 bytes) as a new
        // script of the game's own VM; its outputs land in the script slot's locals. Returns the slot's address, 0
        // when the engine is not running or no slot is free.
        std::function<uint32_t(const uint8_t *bytes, size_t size, const char *name)> startScript;
        // vcs::rig::scriptActive: a script we started is still running (and the slot still holds our code).
        std::function<bool(uint32_t slot)> scriptActive;
        // vcs::rig::scriptEvicted: the slot now runs one of the game's own scripts (it was reused after our script
        // ended): its locals are no longer our outputs - read the result from the world instead.
        std::function<bool(uint32_t slot)> slotLost;
        // vcs::rig::cancelCodeScript: take a still-running script back out of the list.
        std::function<void(uint32_t slot)> cancelScript;
        // PS2Runtime::requestStop: end the game after this frame (a join that failed: the game leaves).
        std::function<void()> requestQuit;
        // settings::setState: keep the outfit list for the co-op launcher's dropdown (vcs.ini's coop.outfits).
        std::function<void(const std::string &list)> saveOutfits;
            std::function<void(int kind, int value)> cheat; // host: the guest asked for a world cheat (update 18)
        // Update 13: CWeapon::Fire(weapon, shooter, source) called for one of OUR copies of the other player, so their
        // bullet shows here the way the game shows any ped's (flash, tracer, sound, impact). False: cannot be made.
        std::function<bool(uint32_t weapon, uint32_t shooter, const float source[3])> fireWeapon;
    };

    // Connection / role status, for `coop status` and the log.
    enum class Status
    {
        Off,
        Listening,  // host, waiting for a guest
        Connecting, // guest, asking to join
        Connected,
        Failed,     // the join was refused or timed out, or the link dropped
    };
    const char *statusName(Status s);

    class Runtime
    {
    public:
        // Main thread, before runtime.run(): `config` from readConfig (coop_config.h), `gameId` identifying the
        // build (both sides must match: entity and opcode numbers mean nothing across builds).
        Runtime(Config config, uint32_t gameId, Hooks hooks);
        ~Runtime();

        // Main thread, once: open the socket (host: bind; guest: resolve + first Join). False when the port is
        // taken or the address does not resolve.
        bool start(std::string &error);

        // Game thread, once per game frame (the frame kick), `now` a monotonic clock in seconds.
        void onGameFrame(uint8_t *ram, double now);

        // Game thread (a rig job): leave politely and go silent.
        void stop();

        // The cutscene-load hook (coop_game_hooks.cpp) calls these from inside the game, between frames of the VM:
        // the name it read from the script's arguments (the host sends it with its next CutsceneStart), and the
        // three commands' opcode numbers, read out of the calling scripts themselves (the game is the authority -
        // the host tells the guest, whose own scripts never run a cutscene to learn them from). Tests call them
        // directly.
        void noteCutsceneName(const char *name) { m_hookedName = name ? name : ""; }
        void noteCutsceneOpcode(int which, uint16_t number); // 0 load, 1 start, 2 clear; 0: not known
        // The hooks ask this before running the game's own cutscene load / start: the guest's story must never
        // show one (the host's cutscene - m_cutsceneActive - is the only one allowed through).
        bool suppressOwnCutscenes() const { return !m_host && !m_cutsceneActive; }
        // The background heartbeat (coop_net.h): the game thread's long loads no longer disconnect the session.
        void enableHeartbeat() { m_session.enableBackgroundHeartbeat(); }

        // Any thread: status, the last failure, the peer once connected.
        Status status() const { return m_status.load(std::memory_order_relaxed); }
        const std::string &failReason() const { return m_fail; }
        const std::string &peerName() const { return m_peer.name; }
        uint16_t localPort() const; // tests: the UDP port the host bound (0: none)
        bool isHost() const { return m_host; }

        // vcs.exe's exit code: 10 when a join failed (never connected), else 0 (the launcher explains it).
        static int exitCode() { return s_exitCode.load(std::memory_order_relaxed); }
        static void setExitCodeForTests(int code) { s_exitCode.store(code, std::memory_order_relaxed); }

        // Tests.
        CutsceneOpcodes cutsceneOpcodes() const { return m_cutscene; }
        const Snapshot &lastSnapshot() const { return m_lastSnapshot; } // host: sent; guest: received
        size_t puppetCount() const; // tests: the guest's snapshot-driven entities
        void testCharOrder(int order) { m_charOrder = order; } // 1: (type, model), 2: (model, type)
        int charOrder() const { return m_charOrder; }
        float guestHealth() const { return m_guestHealth; }
        bool visitorArmed() const { return m_visitorArmed; }

        // Any thread (the game's key poll): the guest asks to be revived and dropped next to the host - the F9 key.
        // Ignored on the host. Taken at the next frame kick.
        void requestTeleportToHost() { m_teleportRequested.store(true, std::memory_order_relaxed); }
        // F10 ("Ride as passenger", remappable): warp our player into the nearest car's passenger seat - a host's
        // car on the guest (or the guest-driven one on the host), so two players can share one car. Any thread.
        void requestCheat(uint8_t kind, int value) // any thread; guest
        {
            std::lock_guard<std::mutex> lock(m_cheatMutex);
            if (m_cheats.size() < 32)
                m_cheats.push_back({kind, static_cast<int16_t>(value)});
        }
        void setCheatState(bool god, bool neverWanted) // the F2 cheats that the co-op has to honour itself
        {
            m_god.store(god, std::memory_order_relaxed);
            m_neverWanted.store(neverWanted, std::memory_order_relaxed);
        }
        void requestPassengerSeat() { m_passengerRequested.store(true, std::memory_order_relaxed); }
        // The game's own enter-vehicle key (F): beside a car the other player drives (its doors are locked for us)
        // it means "ride with them". Any thread.
        void requestEnterKey() { m_enterKeyRequested.store(true, std::memory_order_relaxed); }
        // F11: dump our own ped's and the other player's puppet ped's memory into the log (any thread)
        void requestPedProbe() { m_probeRequested.store(true, std::memory_order_relaxed); }
        // The game thread (a text-opcode hook, coop_game_hooks.cpp): a mission text command ran in OUR VM - the
        // host queues it for the guest. `key` is NUL-terminated, at most 8 characters.
        // The Fire hook (coop_game_hooks.cpp, the game thread): `shooter` fired `weapon`. The local player's shots are
        // counted; checkShot sends them.
        void noteFire(const uint8_t *ram, uint32_t weapon, uint32_t shooter);
        void setFireHooked(bool on) { m_fireHooked = on; }
        void noteMissionText(uint16_t opcode, const char *key, const int32_t *args, uint8_t count, uint8_t floatMask);

        // Tests: the last text event the host queued / the guest ran (opcode 0: none yet).
        TextEvent lastTextEvent() const { return m_lastText; }
        // Tests: is the player seated in a vehicle right now, and where (the seat role: 1 driver, 2 passenger).
        int seatRole() const { return m_seatRole; }
        uint16_t seatCarHandle() const { return m_seatCarHandle; }

    private:
        // How a puppet ped is being animated (update 20): the walk / run / sprint objective the game's own
        // animation plays by, and where it was last pointed. The position itself is written every frame from the
        // sender's track (exact, interpolated) - the objective is there only so the game plays the right anim: the
        // two together are what keeps the feet on the moving ground, which the old pull-and-teleport scheme kept
        // breaking (the sliding the players saw).
        struct Gait
        {
            int mode = 0; // 0 standing, 1 walking, 2 running, 3 sprinting
            float goal[2] = {0.0f, 0.0f};
            double orderedAt = -100.0;
            bool prepared = false; // the puppet was told to ignore threats (it is a puppet: it decides nothing)
        };
        struct Pending;      // a one-shot script whose outputs we read when it ends
        struct Puppet;       // an entity we show for the host's world (guest side)
        struct RemotePlayer; // the other player, as a ped (and a vehicle) in our world

        // ---- frame pieces --------------------------------------------------------------------------------------------
        void pump(double now);              // session update + join failure / disconnect handling
        void onMessage(bool reliable, const uint8_t *data, size_t size);
        void runScripts(uint8_t *ram);      // finished scripts' outputs, model loads, timeouts
        uint32_t runScript(uint8_t *ram, const Scm &code);
        bool modelLoaded(const uint8_t *ram, uint16_t model) const;
        bool requestModel(uint8_t *ram, uint16_t model); // true: loading or loaded (a wait is on)
        bool modelBlocked(uint16_t model) const; // a load failed recently: leave it be for now
        void blockModel(uint16_t model);

        // ---- game memory (coop_addrs.h) ------------------------------------------------------------------------------
        static uint32_t rd32(const uint8_t *ram, uint32_t a);
        static uint16_t rd16(const uint8_t *ram, uint32_t a);
        static uint8_t rd8(const uint8_t *ram, uint32_t a);
        static float rdf(const uint8_t *ram, uint32_t a);
        static void wr32(uint8_t *ram, uint32_t a, uint32_t v);
        static void wr16(uint8_t *ram, uint32_t a, uint16_t v);
        static void wr8(uint8_t *ram, uint32_t a, uint8_t v);
        static void wrf(uint8_t *ram, uint32_t a, float v);
        static uint32_t poolOf(const uint8_t *ram, uint32_t poolPtr, uint32_t &entries, uint32_t &flags, uint32_t &size);
        static bool handleToEntity(const uint8_t *ram, uint32_t poolPtr, uint32_t entrySize, uint16_t handle, uint32_t &entity);
        static uint16_t entityToHandle(const uint8_t *ram, uint32_t poolPtr, uint32_t entrySize, uint32_t entity);
        bool inGame(const uint8_t *ram) const;
        uint32_t playerPed(const uint8_t *ram) const;
        void writeHeading(uint8_t *ram, uint32_t entity, float heading);
        // position + heading + move speed (m/s) into the entity, if the position is one the game may be given
        void writePose(uint8_t *ram, uint32_t entity, const float pos[3], float heading, const float vel[3]);
        // update 20: the same, and the entity's WHOLE turn with it - the right / forward / up rows from the
        // quaternion the sender's states carry (a car's flip, roll and pitch: writeHeading alone turned the rows
        // flat on the ground). A quaternion that is not there (zeros: a ped, an older packet) falls back to the
        // heading, exactly as before.
        void writePoseFull(uint8_t *ram, uint32_t entity, const float pos[3], const float rot[4], float heading,
                           const float vel[3]);
        // the vehicle's orientation read out of its matrix rows, as a quaternion (zeros when the rows are nothing)
        void readEntityRot(const uint8_t *ram, uint32_t entity, float rot[4]) const;
        // the state to draw now for a track, `delayMs` in the past (false: nothing known yet)
        bool sampleTrack(const InterpTrack &track, const ClockSync &clock, int delayMs, bool linear, Snap &out) const;
        uint32_t nowMs() const { return static_cast<uint32_t>(m_lastNow * 1000.0); }
        void findCutsceneOpcodes(const uint8_t *ram);
        void confirmLoadOpcode(const uint8_t *ram, const std::string &name);
        void removeEntity(uint8_t *ram, uint32_t entity, bool isVehicle);
        // The ped a create script made, found in the world instead of in the script's locals: created at `pos`, in
        // `model`, wearing the health mark (99) the script wrote after CREATE_CHAR. The game reuses a finished
        // script's slot and re-initialises its locals before the next frame kick can read them - the mark recovers
        // the create anyway (the ped itself is fully made; only the handle went).
        uint16_t findMarkedPed(const uint8_t *ram, uint16_t model, const float pos[3]) const;
        // The cutscene command numbers are ours to share (the guest's own story never runs one to learn from):
        // sent once they are known, again when the peer changes (a rejoin).
        void sendCutsceneOps();

        // ---- the other player, as a ped (and a vehicle) in our world -------------------------------------------------
        void ensureRemotePlayer(uint8_t *ram, double now);
        void updateRemotePlayer(uint8_t *ram, double now);
        void dropRemotePlayer(uint8_t *ram);
        void probeCharOrder(uint8_t *ram); // CREATE_CHAR's argument order, once, with the player's own model 0
        uint32_t createPedPuppet(uint8_t *ram, uint16_t model, const float pos[3], const char *what,
                                 const std::function<void(uint8_t *, uint32_t)> &onHandle,
                                 const std::function<void()> &onFail = {}); // returns the script slot
        void createVehiclePuppet(uint8_t *ram, uint16_t model, const float pos[3], float heading, const char *what,
                                 const std::function<void(uint8_t *, uint32_t)> &onHandle,
                                 const std::function<void()> &onFail = {}); // onFail: the car never came out
        Puppet *findPuppet(uint16_t netId);
        Puppet *findPuppetByHandle(uint16_t handle, uint8_t kind);

        // ---- the player, as the other side sees it -------------------------------------------------------------------
        bool buildPlayerState(const uint8_t *ram, PlayerState &out);
        void sendPlayerState(double now);
        void checkShot(const uint8_t *ram); // the weapon state 0 -> 1: a shot left the barrel

        // ---- host only ------------------------------------------------------------------------------------------------
        void hostFrame(uint8_t *ram, double now);
        void sendSnapshot(const uint8_t *ram, double now);
        void watchCutscene(const uint8_t *ram);
        void applyShot(uint8_t *ram, const ShotEvent &shot);
        void watchWorldReset(const uint8_t *ram, double now);

        // ---- the player's seat, and the car that must not be removed under them (update 8) -------------------------
        // A ped that leaves one of the host's cars used to die: the game releases the emptied car to its own
        // traffic (the exit makes it ambient), the cull flags it bRemoveFromWorld (the game's own [world] log says
        // "car vanished in view ... removed from 0x198480", the world's remove pass, right at the exit) and a
        // removed car DELETES ITS OCCUPANTS (game-internals.md: CCarCtrl::PossiblyRemoveVehicle) - the ped was still
        // climbing out. So the car we sit in, and for a few seconds the one we just left, has the flag cleared at
        // every frame kick (the cull sets it in the car step, after the world's remove pass - the next kick clears
        // it before the pass can act), and a death in that window revives the player where they stand.
        void guardCar(uint8_t *ram);
        void takeSeat(uint8_t *ram, double now);   // driver / passenger seat bookkeeping + the guard window
        void takeSeatLeave(uint8_t *ram, double now); // the leaving half (also a seat-to-seat hop)
        void passengerSeat(uint8_t *ram, double now); // the key: warp into the nearest car's passenger seat
        int m_seatRole = 0;            // 0 on foot, 1 at the wheel, 2 riding as a passenger
        uint16_t m_seatCarHandle = 0;  // the pool handle of the car we sit in (ours: driver or passenger)
        uint16_t m_seatCarNetId = 0;   // the host's netId of that car (0: it is one of ours / our own local car)
        uint16_t m_guardCarHandle = 0; // the car the exit guard keeps alive next (what we just left)
        double m_guardCarUntil = -100.0; // ... and for how long (the freeze-and-hold window, a little past it)
        double m_exitGraceUntil = -100.0; // a death in this window after leaving a car is undone in place
        double m_lastInPlaceReviveAt = -100.0; // ... at most once a second, so a broken exit cannot spam the log
        double m_passengerWarpAt = -100.0;  // when our passenger-seat warp ran (the ride is reported from it)
        std::atomic<bool> m_god{false}, m_neverWanted{false};
        std::mutex m_cheatMutex;
        std::vector<std::pair<uint8_t, int16_t>> m_cheats;
        void sendCheats(double now);
        void freezeRemoteDriven(uint8_t *ram, uint16_t car); // host: the car the guest's reports move
        uint16_t m_remoteDriven = 0, m_ownCarHandle = 0, m_unfrozenCar = 0;
        std::atomic<bool> m_passengerRequested{false}; // the passenger key (any thread)

        // ---- update 9: animation by objectives, entering / leaving cars, the sky --------------------------------
        void animatePed(uint8_t *ram, uint16_t handle, uint32_t entity, Gait &gait, const float pos[3], float heading,
                        const float vel[3]);
        void tickEnter(uint8_t *ram, double now);  // our own walk-to-the-passenger-door, or its fallback warp
        void warpSelfPassenger(uint8_t *ram, uint16_t car);
        void lockPeerCar(uint8_t *ram, double now, uint16_t car); // the car the other player drives: no jacking
        float carSpeed(const uint8_t *ram, uint32_t entity) const;
        // update 15: the seat the car itself lists this ped in (1 driver, 2 passenger, 0 not listed)
        static int listedSeat(const uint8_t *ram, uint32_t car, uint32_t ped);
        void cutsceneGuestFrame(uint8_t *ram, double now); // the host's world setup, then the load; the player held
        void cutsceneHostFrame(uint8_t *ram, double now);  // where the host's cutscene camera is, for the guest
        void setCarProofs(uint8_t *ram, uint16_t car, bool on);
        std::vector<TextEvent> m_worldQueue; // guest: the host's world commands, run one a frame, in order
        double m_cutsceneLoadAt = 0.0, m_camAskedAt = -100.0;
        bool m_playerFrozen = false, m_camSent = false;
        float m_camSentPos[3] = {0, 0, 0};
        uint16_t m_peerCarHandle = 0; // guest: our PUPPET of the car the host drives (moved by their state)
        double m_unlistedSince = -1.0;
        int m_loggedSeat = 0;
        void syncSky(uint8_t *ram, double now);
        bool m_clockRunning = true; // the game's clock moved: scripts run, so new orders do not pile up
        int m_ordersThisFrame = 0;   // walk / run orders, capped so the script slots are never used up
        uint16_t m_enterHandle = 0;
        double m_enterAt = -1.0, m_lastBounceAt = -100.0, m_lockedAt = -100.0, m_skyFixAt = -100.0;
        uint16_t m_lockedCar = 0;
        std::atomic<bool> m_enterKeyRequested{false};

        // ---- animation: the group, and running -------------------------------------------------------------
        // Whether a ped ANIMATES is its own state: a script-created ped plays nothing (T-pose) until it is told
        // which set of walk / run / idle anims to use. SET_ANIM_GROUP_FOR_CHAR with the local player's own group
        // (read live with GET_ANIM_GROUP_FROM_CHAR, so no group number is guessed) makes the game's own move-state
        // machinery drive it: idle at speed zero, and SET_CHAR_RUNNING by the snapshot's speed picks walk over run.
        bool applyAnimGroup(uint8_t *ram, uint16_t handle); // one script: read the player's group, set it on the ped
        void driveAnimState(uint8_t *ram, double now, uint16_t handle, bool &running, bool &animApplied,
                             float speed2D);
        bool m_gaitLogged = false;
        bool m_animGroupLogged = false; // the log line about the animation set fires once per session

        // ---- mission text (docs/COOP.md "Mission text") -------------------------------------------------------
        void sendMissionText(double now);   // host: the queue the hooks filled, deduplicated, to the guest
        void runMissionText(uint8_t *ram, const TextEvent &t); // guest: re-run the command on our own VM
        std::vector<TextEvent> m_textQueue;  // host: what the hooks saw since the last frame
        TextEvent m_lastText;                // host: the last one sent (the dedupe); guest: the last one run
        double m_lastTextAt = -100.0;

        // ---- guest only -----------------------------------------------------------------------------------------------
        void guestFrame(uint8_t *ram, double now);
        void suspendStory(uint8_t *ram); // the guest's own story never runs: scripts asleep, its cutscenes cleared
        void visitorMode(uint8_t *ram, double now);
        void updatePuppets(uint8_t *ram, double now);
        void playCutscene(uint8_t *ram, const std::string &name);
        void endCutscene(uint8_t *ram);
        void resync(uint8_t *ram);
        void revivePlayer(uint8_t *ram);                                  // health, dying state and removal flags
        void recoverGuest(uint8_t *ram, double now, const char *why);     // revive + next to the host
        void standBesideUs(const uint8_t *ram, float out[3]) const;       // 2 m from our own player
        void writeOutfitsList(uint8_t *ram);

        // ---- both, every frame ------------------------------------------------------------------------------------------
        void noPause(uint8_t *ram);                 // the pause menu's pause off: the world runs while the menu is up
        void bootFlow(uint8_t *ram, double now);    // the opening sequence's cutscenes cut, until the game is the player's
        void watchPlayerOutfit(const uint8_t *ram); // the player's model changes: outfit list entries
        bool playerControllable(const uint8_t *ram) const;

        // ---- state (game thread only, except the atomics) -------------------------------------------------------------
        Config m_config;
        uint32_t m_gameId = 0;
        Hooks m_hooks;
        Session m_session;
        std::atomic<Status> m_status{Status::Off};
        std::string m_fail;
        PeerInfo m_peer;
        PeerInfo m_self;
        bool m_host = false;
        bool m_everConnected = false;
        bool m_giveUpLogged = false;
        bool m_peerDropped = false; // the disconnect callback: drop the puppet at the next frame kick

        double m_lastNow = -1.0, m_lastDt = 1.0 / 30.0;
        uint32_t m_tick = 0;      // our frame counter, on the wire
        uint32_t m_clockMs = 0;   // CTimer's ms (stands still while paused)
        double m_lastState = -1.0, m_lastSnapshotAt = -1.0, m_lastShotAt = -1.0;

        std::vector<Pending> m_pending;
        std::vector<std::pair<uint16_t, double>> m_modelWaits;    // requested, loading
        std::vector<std::pair<uint16_t, double>> m_modelBlocked;  // failed until
        CutsceneOpcodes m_cutscene;
        bool m_cutsceneScanDone = false;
        int m_scanAttempts = 0;      // the table scan is retried: it has failed on a real build (thunked entries)
        double m_scanNextAt = -1.0;
        bool m_cutsceneOpsSent = false; // host: the learned command numbers were told to this guest
        // update 13: how the cutscene commands were found
        bool m_cutsceneFromTable = false;         // read from the handlers' code (or told by the host): final
        uint16_t m_hookedOps[3] = {0, 0, 0};      // what the hooks saw running (used only when the scan found nothing)
        std::vector<uint16_t> m_opCandidates[3];  // every handler whose code reaches the load / start / clear function
        std::string m_loadChecked;                // the cutscene whose load command was checked against the script
        std::string m_pendingCutscene;            // guest: the host's cutscene, waiting for the command numbers
        int m_charOrder = 0;    // CREATE_CHAR's argument order, probed in game: 1 (type, model), 2 (model, type)
        uint32_t m_probeSlot = 0; // the probe's script while it runs (one probe at a time)
        std::string m_hookedName;

        uint8_t m_cutsceneState = 0; // the manager's +0x34 as of the last frame
        bool m_cutsceneActive = false; // one is playing (the authority side's)
        bool m_cutsceneStarted = false; // guest: our START went out for it
        uint32_t m_lastPed = 0;       // world-reset watch

        PlayerState m_selfState;
        bool m_selfValid = false;
        PlayerState m_peerState;
        // how the other player (and the host's traffic) move here: each peer's clock related to ours, and the last
        // states of the other player, drawn a little in the past between the two around that moment (coop_logic.h:
        // VCCoop's scheme). Reset on every (re)connect: a peer whose game restarted counts from zero again.
        ClockSync m_peerClock, m_hostClock;
        InterpTrack m_peerTrack;
        uint8_t m_lastPeerArea = 0;       // the other player's area as last seen
        double m_lastAreaWarp = -10.0;    // when we last followed the host into / out of an interior
        bool m_warnedWarpSlot = false;
        uint16_t m_lastSentFlags = 0, m_lastSentVeh = 0;
        struct LateCheck
        {
            uint16_t handle;
            int frames;
            const char *what;
            std::function<void(uint8_t *, uint32_t)> onHandle;
            std::function<void()> onFail;
        };
        std::vector<LateCheck> m_lateChecks; // a script said it made a car but the pool does not show it yet: look again
        void runLateChecks(uint8_t *ram);
        void advanceRemote(uint8_t *ram);
        void diagLine(uint8_t *ram, double now);
        std::atomic<bool> m_probeRequested{false};
        unsigned m_probeCount = 0;
        void pedProbe(uint8_t *ram);
        // The seats (update 8 reworks the wheel): buildPlayerState sets m_seatRole / m_seatCarHandle every frame;
        // takeSeat acts on the changes - the guest taking the wheel of a host's car unfreezes it (a frozen car
        // cannot be driven), leaving it freezes the car where it stands and keeps the host's snapshots from moving
        // it for a moment; and the exit guard below is (re)armed.
        uint16_t m_drivingHandle = 0;   // our entity handle of the car we are seated in (host or guest, any car), else 0
        uint16_t m_wheelNetId = 0, m_wheelHandle = 0, m_wheelModel = 0; // the host's car whose wheel we hold, unfrozen
        int m_wheelRole = 0;           // the seat we hold: 1 the wheel, 2 riding as a passenger (update 8)
        uint16_t m_heldNetId = 0;       // a car we just left: not written from the snapshots until m_heldUntil
        double m_heldUntil = 0.0, m_leftWheelAt = -100.0;
        double m_lastDiag = 0.0;
        uint32_t m_statesReceived = 0, m_snapshotsReceived = 0, m_staleDropped = 0, m_tickRestarts = 0;
        uint32_t m_newestPeerTick = 0, m_newestShotTick = 0, m_newestSnapshotTick = 0;
        std::unique_ptr<RemotePlayer> m_remote;
        uint32_t m_remoteSlot = 0; // the remote ped's create script while it runs
        double m_remoteRetryAt = 0.0;
        uint16_t m_pendRemoteModel = 0; // the model we wait for to make the remote ped

        Snapshot m_lastSnapshot;
        std::vector<Puppet> m_puppets;
        float m_guestHealth = 100.0f;   // the host's copy of our health (the diag line shows it; it follows our reports)
        double m_deadSince = -1.0;     // update 12: our own death, locally - the respawn comes 2 s after it
        uint16_t m_drivingNetId = 0; // the host entity whose wheel we hold (0 on foot, 0xFFFF own car)
        bool m_visitorArmed = false;
        double m_playerSince = -1.0;
        bool m_warpToPeer = false;
        std::atomic<bool> m_teleportRequested{false}; // the teleport key (any thread)
        double m_lastRecoverAt = -100.0;               // guest: the last revive + warp
        double m_remoteDeadSince = -1.0;               // host: the guest's puppet has been dead since
        uint32_t m_weaponState[10] = {};
        bool m_copsWereOut = false;                     // update 12: the guest's spawners are open while anyone is wanted
        double m_peerReviveLoggedAt = -1.0;             // our copy of them stood back up (throttled)
        // update 13: damage between the players, and the guns in hand
        double m_hitRecvAt = -10.0, m_rayHitAt = -10.0; // a hit event / a ray hit landed on us (one shot hurts once)
        double m_hitSentAt = -10.0, m_ownWeaponCheckAt = -1.0, m_hitLoggedAt = -10.0;
        uint32_t m_newestHitTick = 0;
        void applyHit(uint8_t *ram, const HitEvent &hit);
        void adoptCar(uint8_t *ram, uint16_t handle);
        // Update 17: the other player's copy ATTACKS (the game's own AI: shooting and fighting animations, the muzzle
        // flash, the sound) at what their shot or blow hit here
        void beginAttack(uint16_t target, bool targetIsPlayer, double now, double hold);
        void tickAttack(uint8_t *ram, double now);
        void endAttack(uint8_t *ram);
        uint16_t m_atkTarget = 0;
        bool m_atkTargetIsPlayer = false, m_atkActive = false, m_atkProofed = false;
        double m_atkUntil = -1.0, m_atkOrderedAt = -10.0;
        int m_atkLogged = 0;
        uint16_t m_adoptCarHandle = 0;   // update 16: our ghost of the host's car, which we ride in, waiting to become traffic
        double m_adoptCarUntil = -1.0;
        double m_keptCarLoggedAt = -10.0;
        // update 16: the guest asks for a cutscene's scene again while it plays (interiors load over seconds)
        double m_cutsceneStartedAt = -100.0, m_streamAssistAt = 0.0;
        int m_streamAssistLogged = 0;
        bool m_camSeen = false;
        float m_camAt[3] = {0, 0, 0};
        void puppetFire(uint8_t *ram, const ShotEvent &shot);
        bool m_fireHooked = false;      // the Fire hook is in: shots come from it (else from the weapon slots' state)
        uint32_t m_firePending = 0;     // shots the local player fired since the last frame
        uint8_t m_firedType = 0;        // ... and the last one's weapon type
        bool m_puppetFireOff = false;   // (update 17: only tried with VCS_COOP_PUPPET_FIRE=1; the attack objective shows the bullets)   // the Fire call for the other player's copy failed once: not tried again
        uint32_t m_puppetShots = 0;
        uint32_t m_ammoSeen[10] = {};   // clip per slot (the fallback test: a clip that went down is a shot)
        void showPeerWeapon(uint8_t *ram, uint32_t pedEntity, double now);
        void keepOwnWeaponModel(uint8_t *ram, double now);
        double m_peerHealLoggedAt = -1.0;               // they healed, our copy followed (throttled)
        bool m_outfitsWritten = false;
        uint8_t *m_frameRam = nullptr;

        // the boot: the opening sequence (flyover, intro cutscene) is cut until the game is the player's; from then on
        // never again - the story's cutscenes are the host's to show
        bool m_bootDone = false;
        double m_bootStableSince = -1.0;
        double m_bootCutAt = -100.0;
        int m_bootCuts = 0;
        bool m_noPauseLogged = false;
        uint16_t m_lastOutfitModel = 0;
        std::vector<uint16_t> m_wornModels;       // what the player wore (in wear order, newest last)
        std::string m_lastOutfitsList;            // the last list handed to the launcher (writes only on change)
        double m_remoteCreateLoggedAt = -1.0;     // the remote player's create attempts, logged at most every 5 s
        int m_remoteCreateFails = 0;               // the remote ped did not appear this many times: the fallback ped
        bool m_readyLogged = false;                // the world is up and the player is in control (the lobby's Go)
        // the guest's story-less world: the intro's fade undone, its own cutscenes cleared (the host's are ours)
        double m_storyFadeAt = -1.0;
        double m_storyCutAt = -1.0;
        // the connection / sync log (the report a player sends back)
        Session::State m_lastSessionState = Session::State::Idle;
        bool m_firstPeerStateLogged = false, m_firstSnapshotLogged = false;
        double m_lastSnapshotLogAt = -1.0, m_lastPuppetLogAt = -1.0;

        static std::atomic<int> s_exitCode;

        Runtime(const Runtime &) = delete;
        Runtime &operator=(const Runtime &) = delete;
    };

    // The one runtime, made by coop::startup (coop_game_hooks.cpp); the frame kick reads it. Null until then.
    Runtime *runtime();
}
