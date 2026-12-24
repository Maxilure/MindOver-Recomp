// =============================================================================
// net/transport.h -- pluggable transport interface for online multiplayer
// =============================================================================
//
// WHAT: a minimal packet transport abstraction so the state-synchronization
// layer (net/state_sync.h) never depends on a specific socket or SDK backend.
//
// BACKENDS (planned / implemented):
//   1. UdpTransport (net/udp_transport.cpp) -- direct LAN / IP over UDP with a
//      lightweight reliable-channel ACK layer. Zero external dependencies.
//   2. SteamTransport (net/steam_transport.cpp) -- Steam's networking, loaded
//      at run time (net/steam_api.h): peers by Steam ID, Valve's relay = no
//      port forwarding. Joined from Join Game's list of open lobbies.
//   A host opens ONE of them, the network picked in Play Online. (Until
//   2026-12-24 a Steam host opened its UDP port too: anyone with the address
//   could then walk into a lobby that says "Invite Only".)
//
// THREADING: callers drive Poll() from the game's main loop (non-blocking),
// so no background threads touch guest memory or race with the game.
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace net {

// Opaque handle for a connected remote endpoint. PeerId 0 is invalid/none.
using PeerId = uint32_t;
constexpr PeerId kInvalidPeer = 0;

struct PeerEvent {
  enum class Type {
    kConnected,
    kDisconnected,
    kPacket,
  };
  Type type = Type::kPacket;
  PeerId peer = kInvalidPeer;
  const uint8_t* data = nullptr;
  size_t size = 0;
  bool reliable = false;
  // kDisconnected only: true = the peer said goodbye (its Close() sent the
  // disconnect notice: it quit on purpose); false = it went SILENT for the
  // transport's timeout (crash, network gone, PC switched off). The session
  // tells players which one happened ("left" vs "lost connection",
  // notes/online-coop.md s.16.6).
  bool closed_by_peer = false;
};

using EventCallback = std::function<void(const PeerEvent&)>;

class ITransport {
 public:
  virtual ~ITransport() = default;

  // Listen for incoming clients on `port` (UDP).
  virtual bool Host(uint16_t port) = 0;

  // Connect to a host at `address:port` (IPv4 dotted quad or hostname).
  virtual bool Connect(std::string_view address, uint16_t port) = 0;

  // Close the socket and forget all peers.
  virtual void Close() = 0;

  // True while hosting or connecting/connected.
  virtual bool IsOpen() const = 0;
  virtual bool IsHost() const = 0;

  // Non-blocking poll: drains incoming packets, resends unacked reliable
  // packets, and times out silent peers. Invokes `cb` for every event.
  virtual void Poll(const EventCallback& cb) = 0;

  // A HOST's peers start as strangers: they can be answered (Send), but
  // Broadcast leaves them out until the session gives them a place. (Someone
  // refused, or still waiting for the answer, would else get everything the
  // players get, the host's save at Start included, and act on it.) A guest's
  // host needs no Admit.
  virtual void Admit(PeerId peer, bool in) = 0;

  // Send a payload (up to ~1200 bytes) to one peer, or to every admitted one.
  virtual bool Send(PeerId peer, const uint8_t* data, size_t size, bool reliable) = 0;
  virtual void Broadcast(const uint8_t* data, size_t size, bool reliable,
                         PeerId exclude = kInvalidPeer) = 0;

  // The Steam ID of a peer that came over Steam, 0 for any other (net/lobby.h
  // CheckAccess: friends only, invite only).
  virtual uint64_t PeerSteamId(PeerId peer) const { (void)peer; return 0; }

  // Last error message if Host() or Connect() returned false.
  virtual std::string LastError() const = 0;
};

// Creates the direct LAN / IPv4 UDP transport (net/udp_transport.cpp).
std::unique_ptr<ITransport> CreateUdpTransport();

// Steam's networking (net/steam_transport.cpp). Connect() takes the host's
// Steam ID in decimal; fails when Steam isn't available (net/steam_api.h).
std::unique_ptr<ITransport> CreateSteamTransport();

// --online_join addresses that start with this go over Steam (as Join Game's
// list does):
// "steam:76561198000000000".
inline constexpr std::string_view kSteamAddressPrefix = "steam:";

}  // namespace net
