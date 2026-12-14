// Co-op networking: one host, one guest, over UDP (docs/COOP.md).
//
// A Session is a single connection, polled from one thread: call update(now) every frame (or faster) with a
// monotonic clock in seconds. Nothing blocks. The caller supplies the clock, so tests run a simulated one.
//
//   - Handshake: the guest sends Join until the host answers Accept (or Reject: wrong build, host busy).
//   - Reliable messages: in order, exactly once, resent until acknowledged (state changes, cutscene events).
//   - Unreliable messages: fire and forget (positions, snapshots); the receiver drops stale ones by the tick in
//     the payload.
//   - A heartbeat every 0.5 s keeps an idle link alive; 30 s of silence disconnects.
//
// The heartbeat (and the join retries) are also sent from a small background thread, on its own steady clock: the
// game thread can stall for tens of seconds inside a load (LOAD_SCENE, a cutscene's stream, a save) and while it is
// blocked nothing here pumps - without the background beat a load longer than the timeout disconnected the session
// (both sides logged "timed out" while the games went on playing alone). The thread only sends; everything that
// calls back into the game stays on the game thread's update().
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace vcs::coop
{
    constexpr uint8_t kProtocolVersion = 6; // update 20: the full vehicle rotation (PlayerState's and EntityRecord's
                                            // quaternion - a flip is a flip on both sides now); update 13: HitEvent
    constexpr uint16_t kDefaultPort = 47020;
    // One UDP datagram without fragmentation on a typical path. sa-coop's authors found that large datagrams are what VPNs,
    // mobile links and some routers drop, and that a reliable packet that never gets through ends the connection: 1200 bytes
    // there for the whole datagram. Payload + our 10-byte header + UDP/IP stays under that here.
    constexpr size_t kMaxPayload = 1100;

    // Who is on the other end of the link.
    struct PeerInfo
    {
        std::string name; // up to 16 bytes
        uint16_t outfit = 0; // the model index of the outfit the player chose (docs/COOP.md "Outfits")
    };

    // The co-op's own code version, logged at start and carried by the Join (the protocol version above): a player
    // running an older game build sees a clean refusal instead of silently broken sync (coop_runtime.cpp logs it).
    constexpr uint32_t kCoopCodeVersion = 20; // the update number: the log's banner names it, so a log says what built it

    struct Callbacks
    {
        std::function<void(const PeerInfo &peer)> onConnected;
        std::function<void(const std::string &reason)> onDisconnected; // after a connection; also a failed join
        // A message from the peer; `reliable` says which kind it was. The pointer is valid during the call only.
        std::function<void(bool reliable, const uint8_t *data, size_t size)> onMessage;
    };

    // How the link is doing: logged by the runtime now and then (and before a disconnect), so a bad connection can be
    // told from a bad build.
    struct LinkStats
    {
        uint32_t datagramsSent = 0;
        uint32_t datagramsReceived = 0;
        uint32_t reliableSent = 0;  // reliable messages handed in
        uint32_t resends = 0;       // reliable datagrams sent again because no ack came in time
        uint32_t unacknowledged = 0; // reliable messages waiting for an ack right now
        int rttMs = -1;             // round trip as measured by the pings (smoothed); -1: not measured yet
        double silentFor = 0.0;     // seconds since anything came from the peer
    };

    class Session
    {
    public:
        enum class State
        {
            Idle,
            Listening,  // host, waiting for the guest
            Connecting, // guest, Join sent
            Connected,
            Failed, // join refused or timed out (reason from onDisconnected, failReason())
        };

        Session();
        ~Session();
        Session(const Session &) = delete;
        Session &operator=(const Session &) = delete;

        // `gameId` identifies the game build (both sides must match: the recompiled game's code is part of the
        // protocol - entity indices mean nothing across different builds).
        void setGameId(uint32_t gameId);
        void setLocal(const PeerInfo &info);
        void setCallbacks(Callbacks callbacks);

        // Host: bind a UDP port (0: any free one, see localPort()). False when the port is taken.
        bool host(uint16_t port);
        // Guest: resolve `address` (dotted IPv4 or a name) and start joining. False when it cannot be resolved.
        bool join(const std::string &address, uint16_t port, double now);
        // Leave politely (the peer hears it at once instead of after the timeout) and close the socket.
        void close();

        // Pump: receive, resend, heartbeat, time out. Callbacks run inside.
        void update(double now);

        // Start the background heartbeat thread (see the file comment): the game side calls this once host()/join()
        // has the socket up. Tests leave it off - their simulated clock stays the only driver.
        void enableBackgroundHeartbeat();

        // False when the link is not up, the payload is over kMaxPayload, or (reliable) 64 messages are still
        // unacknowledged - the caller decides whether to drop or retry.
        bool sendReliable(const uint8_t *data, size_t size, double now);
        bool sendUnreliable(const uint8_t *data, size_t size, double now);

        State state() const;
        bool isHost() const;
        uint16_t localPort() const;
        const std::string &failReason() const;
        size_t unacknowledged() const;
        // The smoothed round-trip time in milliseconds (timestamped pings, sm64coopdx's scheme), -1 before the first.
        int rttMs() const;
        LinkStats stats() const;
        // Tests only: each datagram this session sends is dropped with this probability (0..1).
        void setSendDropRate(float rate);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
