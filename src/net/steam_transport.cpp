// =============================================================================
// net/steam_transport.cpp -- online co-op over Steam
// =============================================================================
//
// WHAT: a net::ITransport backend (transport.h):
//
//   SteamTransport -- packets through Steam's networking (steam_api.h), peers
//     named by Steam ID. Steam does the hard parts: finding a path between two
//     home routers (or relaying through Valve's servers), encryption, resends
//     and order for reliable packets. This class only keeps the same promises
//     the UDP transport makes to the session code (state_sync.cpp):
//       * a GUEST's host is peer 1 from Connect() on, sendable at once (no
//         "connected" event for it), like UdpTransport;
//       * a HOST gets kConnected the first time a new Steam ID's packet arrives;
//       * kDisconnected after 16 s of silence (closed_by_peer = false), or at
//         once when the other side says goodbye (closed_by_peer = true).
//     Our own framing is ONE byte before every payload: 1 = data, 2 = goodbye.
//
// WHY NO OWN HELLO: the session code already sends its Hello / Welcome
// (reliable) and pings; this layer only needs to notice who is new and who
// went quiet.
// =============================================================================
#include "transport.h"

#include <chrono>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <rex/logging.h>

#include "steam_api.h"

namespace net {
namespace {

using Clock = std::chrono::steady_clock;

// The same patience as the UDP transport (udp_transport.cpp kPeerTimeout: the
// guest's own "waiting for the host" box gives up at 15 s first).
constexpr auto kPeerTimeout = std::chrono::seconds(16);
constexpr uint8_t kKindData = 1;
constexpr uint8_t kKindGoodbye = 2;
// The session code's packets stay under ~1200 bytes; Steam's unreliable limit
// is about the same. Larger reliable ones would still go (Steam splits them).
constexpr size_t kMaxPayload = 64 * 1024;
// Steam guests' ids on a host (UDP's count up from 1: a log line shows which).
constexpr PeerId kSteamPeerBase = 0x10000000u;

class SteamTransport final : public ITransport {
 public:
  ~SteamTransport() override { Close(); }

  bool Host(uint16_t) override {
    Close();
    if (!steam::Init()) {
      last_error_ = "Steam isn't available: " + steam::WhyNotAvailable();
      return false;
    }
    is_host_ = true;
    open_ = true;
    steam::SetHosting(true);
    REXLOG_INFO("Online Steam transport hosting (Steam ID {})", steam::MySteamId());
    return true;
  }

  // `address` = the host's Steam ID in decimal (a lobby picked in Join Game's
  // list, a Steam invite; --online_join=steam:<id> on the command line).
  bool Connect(std::string_view address, uint16_t) override {
    Close();
    if (!steam::Init()) {
      last_error_ = "Steam isn't available: " + steam::WhyNotAvailable();
      return false;
    }
    const uint64_t id = std::strtoull(std::string(address).c_str(), nullptr, 10);
    if (id == 0) {
      last_error_ = "not a Steam ID: " + std::string(address);
      return false;
    }
    is_host_ = false;
    open_ = true;
    Peer host;
    host.steam_id = id;
    host.last_heard = Clock::now();
    peers_[1] = host;  // the host is peer 1, as with UDP
    steam::ExpectHost(id);
    REXLOG_INFO("Online Steam transport targeting Steam ID {}", id);
    return true;
  }

  void Close() override {
    if (!open_) return;
    // Goodbye, reliable: Steam delivers it unless the line is truly gone.
    const uint8_t bye = kKindGoodbye;
    for (const auto& [id, peer] : peers_) {
      steam::SendTo(peer.steam_id, &bye, 1, /*reliable=*/true);
    }
    // Steam flushes queued messages on its own thread; closing the sessions at
    // once could drop the goodbye, so they're left to Steam's idle timeout.
    peers_.clear();
    steam::ExpectHost(0);
    steam::LeaveRoom();  // the Steam lobby behind the session (steam_api.h ROOM)
    if (is_host_) steam::SetHosting(false);
    is_host_ = false;
    open_ = false;
  }

  bool IsOpen() const override { return open_; }
  bool IsHost() const override { return is_host_; }
  std::string LastError() const override { return last_error_; }
  uint64_t PeerSteamId(PeerId peer_id) const override {
    const auto it = peers_.find(peer_id);
    return it == peers_.end() ? 0 : it->second.steam_id;
  }

  bool Send(PeerId peer_id, const uint8_t* data, size_t size, bool reliable) override {
    auto it = peers_.find(peer_id);
    if (!open_ || it == peers_.end()) return false;
    return SendData(it->second.steam_id, data, size, reliable);
  }

  void Admit(PeerId peer_id, bool in) override {
    if (const auto it = peers_.find(peer_id); it != peers_.end()) it->second.admitted = in;
  }

  void Broadcast(const uint8_t* data, size_t size, bool reliable, PeerId exclude) override {
    if (!open_) return;
    for (const auto& [id, peer] : peers_) {
      if (id != exclude && peer.admitted) SendData(peer.steam_id, data, size, reliable);
    }
  }

  void Poll(const EventCallback& cb) override {
    if (!open_) return;
    const auto now = Clock::now();
    std::vector<PeerEvent> leaving;
    steam::Receive([&](const steam::Packet& p) {
      if (p.size == 0) return;
      PeerId id = IdOf(p.from);
      if (id == kInvalidPeer) {
        // Someone new (whether they may join is decided at their Hello:
        // state_sync.cpp). A guest only listens to its host.
        if (!is_host_ || p.data[0] != kKindData) return;
        id = next_id_++;
        Peer peer;
        peer.steam_id = p.from;
        peer.last_heard = now;
        peers_[id] = peer;
        REXLOG_INFO("Online Steam transport: Steam ID {} connected as peer {:#x}", p.from, id);
        if (cb) {
          PeerEvent ev;
          ev.type = PeerEvent::Type::kConnected;
          ev.peer = id;
          cb(ev);
        }
      }
      peers_[id].last_heard = now;
      if (p.data[0] == kKindGoodbye) {
        PeerEvent ev;
        ev.type = PeerEvent::Type::kDisconnected;
        ev.peer = id;
        ev.closed_by_peer = true;
        leaving.push_back(ev);
        return;
      }
      if (p.data[0] != kKindData || !cb) return;
      PeerEvent ev;
      ev.type = PeerEvent::Type::kPacket;
      ev.peer = id;
      ev.data = p.data + 1;
      ev.size = p.size - 1;
      // Steam keeps reliable packets in order; the session code doesn't ask
      // which kind a packet was, so this stays false like UDP's snapshots.
      cb(ev);
    });
    for (const auto& [id, peer] : peers_) {
      if (now - peer.last_heard > kPeerTimeout) {
        PeerEvent ev;
        ev.type = PeerEvent::Type::kDisconnected;
        ev.peer = id;
        leaving.push_back(ev);
      }
    }
    for (const PeerEvent& ev : leaving) {
      auto it = peers_.find(ev.peer);
      if (it == peers_.end()) continue;  // goodbye and timeout in one poll
      REXLOG_INFO("Online Steam transport: peer {:#x} {}", ev.peer,
                  ev.closed_by_peer ? "said goodbye" : "went silent");
      steam::CloseSession(it->second.steam_id);
      peers_.erase(it);
      if (cb) cb(ev);
    }
  }

 private:
  struct Peer {
    uint64_t steam_id = 0;
    Clock::time_point last_heard;
    bool admitted = false;  // Broadcast reaches it (transport.h Admit)
  };

  PeerId IdOf(uint64_t steam_id) const {
    for (const auto& [id, peer] : peers_) {
      if (peer.steam_id == steam_id) return id;
    }
    return kInvalidPeer;
  }

  bool SendData(uint64_t to, const uint8_t* data, size_t size, bool reliable) {
    if (size > kMaxPayload) return false;
    buffer_.resize(size + 1);
    buffer_[0] = kKindData;
    if (size) std::memcpy(buffer_.data() + 1, data, size);
    return steam::SendTo(to, buffer_.data(), buffer_.size(), reliable);
  }

  bool open_ = false;
  bool is_host_ = false;
  std::string last_error_;
  std::map<PeerId, Peer> peers_;
  PeerId next_id_ = kSteamPeerBase;
  std::vector<uint8_t> buffer_;
};

}  // namespace

std::unique_ptr<ITransport> CreateSteamTransport() { return std::make_unique<SteamTransport>(); }

}  // namespace net
