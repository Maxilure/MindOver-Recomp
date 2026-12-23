// =============================================================================
// net/steam_transport.cpp -- online co-op over Steam, and the host's two doors
// =============================================================================
//
// WHAT: two net::ITransport backends (transport.h):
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
//   HostTransport -- what a host opens: UDP (direct IP, port online_port) AND
//     Steam (when available) at the same time, so guests can come either way
//     and nobody picks a mode. Steam peers get ids from kSteamPeerBase up,
//     UDP's stay small, so a peer id says which door it came through.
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
// Steam peers' ids on a host (UDP's count up from 1).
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

  // `address` = the host's Steam ID in decimal (online_menu turns a friend's
  // name into it; --online_join=steam:<id> on the command line).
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
    if (is_host_) steam::SetHosting(false);
    is_host_ = false;
    open_ = false;
  }

  bool IsOpen() const override { return open_; }
  bool IsHost() const override { return is_host_; }
  std::string LastError() const override { return last_error_; }

  bool Send(PeerId peer_id, const uint8_t* data, size_t size, bool reliable) override {
    auto it = peers_.find(peer_id);
    if (!open_ || it == peers_.end()) return false;
    return SendData(it->second.steam_id, data, size, reliable);
  }

  void Broadcast(const uint8_t* data, size_t size, bool reliable, PeerId exclude) override {
    if (!open_) return;
    for (const auto& [id, peer] : peers_) {
      if (id != exclude) SendData(peer.steam_id, data, size, reliable);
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
        // A new guest (Steam already checked it's allowed: steam_api.cpp
        // OnSessionRequest). A guest only listens to its host.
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

// The host's two doors (see the header comment).
class HostTransport final : public ITransport {
 public:
  HostTransport() : udp_(CreateUdpTransport()), steam_(std::make_unique<SteamTransport>()) {}
  ~HostTransport() override { Close(); }

  bool Host(uint16_t port) override {
    const bool udp_ok = udp_->Host(port);
    const bool steam_ok = steam_->Host(port);
    if (!steam_ok) REXLOG_INFO("Online: hosting without Steam ({})", steam_->LastError());
    if (!udp_ok) REXLOG_WARN("Online: hosting without direct IP ({})", udp_->LastError());
    if (!udp_ok && !steam_ok) {
      last_error_ = udp_->LastError() + "; " + steam_->LastError();
      return false;
    }
    return true;
  }
  bool Connect(std::string_view, uint16_t) override {
    last_error_ = "a host transport can't join";
    return false;
  }
  void Close() override {
    udp_->Close();
    steam_->Close();
  }
  bool IsOpen() const override { return udp_->IsOpen() || steam_->IsOpen(); }
  bool IsHost() const override { return true; }
  std::string LastError() const override { return last_error_; }

  bool Send(PeerId peer, const uint8_t* data, size_t size, bool reliable) override {
    return Door(peer).Send(peer, data, size, reliable);
  }
  void Broadcast(const uint8_t* data, size_t size, bool reliable, PeerId exclude) override {
    if (udp_->IsOpen()) udp_->Broadcast(data, size, reliable, exclude);
    if (steam_->IsOpen()) steam_->Broadcast(data, size, reliable, exclude);
  }
  void Poll(const EventCallback& cb) override {
    if (udp_->IsOpen()) udp_->Poll(cb);
    if (steam_->IsOpen()) steam_->Poll(cb);
  }

 private:
  ITransport& Door(PeerId peer) { return peer >= kSteamPeerBase ? *steam_ : *udp_; }

  std::unique_ptr<ITransport> udp_;
  std::unique_ptr<ITransport> steam_;
  std::string last_error_;
};

}  // namespace

std::unique_ptr<ITransport> CreateSteamTransport() { return std::make_unique<SteamTransport>(); }
std::unique_ptr<ITransport> CreateHostTransport() { return std::make_unique<HostTransport>(); }

}  // namespace net
