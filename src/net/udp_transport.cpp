// =============================================================================
// net/udp_transport.cpp -- non-blocking IPv4 UDP transport with reliable ACKs
// =============================================================================
//
// WHAT: implements net::ITransport over plain IPv4 UDP sockets (POSIX on Linux,
// Winsock2 on Windows) for LAN and localhost testing with zero dependencies.
//
// WIRE FRAMING (little-endian, prepended to every datagram):
//   +0  u32  magic       0x31534F4D ("MOS1" = Mind Over Sync v1)
//   +4  u8   flags       bit 0 = reliable (requires ACK)
//                        bit 1 = ack-only control packet
//                        bit 2 = disconnect notice
//   +5  u8   reserved    0
//   +6  u16  seq         reliable sequence number (1..65535; 0 for unreliable)
//   +8  u16  ack         last contiguous reliable sequence received (0 = none)
//   +10 u16  payload_len bytes following this 12-byte header
//
// RELIABILITY (findings/72 s.8): send a bounded window and hold reordered
// packets until every earlier sequence arrives. Retry the oldest unacknowledged
// packet every 120 ms. Unreliable snapshots bypass the window.
// =============================================================================
#include "transport.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
#endif

#include <random>

#include <rex/cvar.h>
#include <rex/logging.h>

// =============================================================================
// A BAD NETWORK, ON PURPOSE (2026-12-18: lag, loss and jitter tested on one
// PC, without a second machine). Every
// datagram this PC sends (snapshots, reliable messages, their resends, ACKs:
// RawSend below is the only way out) can be dropped, held back, shaken in
// order and doubled, and the line can freeze for a moment. The rest of the
// code never knows: the reliable layer resends, the snapshots interpolate.
// Each PC shapes only what IT sends, so the same numbers on every copy = the
// same bad line both ways (a round trip = 2 x lag). Changeable while playing
// (console `flag debug_net_lag_ms 150`). All 0 = off, nothing queued.
// =============================================================================
REXCVAR_DEFINE_INT32(debug_net_lag_ms, 0, "CrashMoM",
                     "Network test: hold back every packet this PC sends by this many ms (one way)");
REXCVAR_DEFINE_INT32(debug_net_jitter_ms, 0, "CrashMoM",
                     "Network test: add 0..N ms more to each packet at random (packets then arrive out of order)");
REXCVAR_DEFINE_INT32(debug_net_loss_pct, 0, "CrashMoM",
                     "Network test: drop this many packets in 100 that this PC sends");
REXCVAR_DEFINE_INT32(debug_net_dup_pct, 0, "CrashMoM",
                     "Network test: send this many packets in 100 twice");
REXCVAR_DEFINE_INT32(debug_net_spike_every_s, 0, "CrashMoM",
                     "Network test: about every N s the line freezes (everything sent meanwhile waits), 0 = never");
REXCVAR_DEFINE_INT32(debug_net_spike_ms, 600, "CrashMoM",
                     "Network test: how long each freeze of debug_net_spike_every_s lasts");

namespace net {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kWireMagic = 0x31534F4Du;  // "MOS1"
constexpr size_t kHeaderSize = 12;
constexpr size_t kMaxDatagram = 1400;
constexpr uint8_t kFlagReliable = 1u << 0;
constexpr uint8_t kFlagAckOnly = 1u << 1;
constexpr uint8_t kFlagDisconnect = 1u << 2;

constexpr auto kResendInterval = std::chrono::milliseconds(120);
// Enough for a normal save (21 chunks), small enough to bound each peer's
// reorder buffer. The sender counts only packets already put on the wire.
constexpr size_t kReliableWindow = 32;
// A peer silent this long is gone. 16 s (was 8, 2026-11-28): a guest shows
// "waiting for the host" from 3 s and gives up at 15 s on its own clock
// (state_sync.cpp HOST LINK); the transport must not drop the host first. The
// host uses the same timeout for a silent guest (a short network hiccup on
// either side survives).
constexpr auto kPeerTimeout = std::chrono::seconds(16);

void CloseSocket(SocketHandle s) {
  if (s == kInvalidSocket) return;
#ifdef _WIN32
  closesocket(s);
#else
  close(s);
#endif
}

bool SetNonBlocking(SocketHandle s) {
#ifdef _WIN32
  u_long mode = 1;
  return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
  const int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return false;
  return fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

void WriteLE16(uint8_t* p, uint16_t v) {
  p[0] = uint8_t(v & 0xFFu);
  p[1] = uint8_t((v >> 8) & 0xFFu);
}
void WriteLE32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v & 0xFFu);
  p[1] = uint8_t((v >> 8) & 0xFFu);
  p[2] = uint8_t((v >> 16) & 0xFFu);
  p[3] = uint8_t((v >> 24) & 0xFFu);
}
uint16_t ReadLE16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
uint32_t ReadLE32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

uint16_t NextReliableSeq(uint16_t seq) { return seq == UINT16_MAX ? 1 : uint16_t(seq + 1); }

// Reliable sequence numbers skip zero. Call with two nonzero numbers.
unsigned ReliableDistance(uint16_t start, uint16_t seq) {
  return seq >= start ? seq - start : unsigned(UINT16_MAX) - start + seq;
}

struct PendingReliable {
  uint16_t seq = 0;
  std::vector<uint8_t> datagram;
  Clock::time_point last_sent;
};

struct Peer {
  PeerId id = kInvalidPeer;
  sockaddr_in addr{};
  Clock::time_point last_heard;
  uint16_t next_reliable_seq = 1;
  uint16_t last_recv_reliable_seq = 0;
  size_t in_flight = 0;
  std::deque<PendingReliable> pending;
  std::map<uint16_t, std::vector<uint8_t>> received;
  bool admitted = false;  // Broadcast reaches it (transport.h Admit)
};

bool SameAddr(const sockaddr_in& a, const sockaddr_in& b) {
  return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

class UdpTransport final : public ITransport {
 public:
  ~UdpTransport() override { Close(); }

  bool Host(uint16_t port) override {
    Close();
    if (!EnsureSocketsInit()) return false;
    sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock_ == kInvalidSocket) {
      last_error_ = "socket() failed";
      return false;
    }
    int reuse = 1;
    setsockopt(sock_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
               sizeof(reuse));
    if (!SetNonBlocking(sock_)) {
      last_error_ = "failed to set non-blocking socket";
      Close();
      return false;
    }
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(port);
    if (bind(sock_, reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
      last_error_ = "bind() failed on UDP port " + std::to_string(port);
      Close();
      return false;
    }
    is_host_ = true;
    REXLOG_INFO("Online UDP transport hosting on port {}", port);
    return true;
  }

  bool Connect(std::string_view address, uint16_t port) override {
    Close();
    if (!EnsureSocketsInit()) return false;

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string addr_str(address);
    const std::string port_str = std::to_string(port);
    if (getaddrinfo(addr_str.c_str(), port_str.c_str(), &hints, &res) != 0 || !res) {
      last_error_ = "could not resolve address: " + addr_str;
      return false;
    }
    sockaddr_in host_addr{};
    std::memcpy(&host_addr, res->ai_addr, sizeof(host_addr));
    freeaddrinfo(res);

    sock_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock_ == kInvalidSocket) {
      last_error_ = "socket() failed";
      return false;
    }
    if (!SetNonBlocking(sock_)) {
      last_error_ = "failed to set non-blocking socket";
      Close();
      return false;
    }
    // Bind ephemeral local port so recvfrom works cleanly on all platforms.
    sockaddr_in local_addr{};
    local_addr.sin_family = AF_INET;
    local_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    local_addr.sin_port = 0;
    if (bind(sock_, reinterpret_cast<const sockaddr*>(&local_addr), sizeof(local_addr)) != 0) {
      last_error_ = "bind() failed for client socket";
      Close();
      return false;
    }

    is_host_ = false;
    Peer host_peer;
    host_peer.id = next_peer_id_++;
    host_peer.addr = host_addr;
    host_peer.last_heard = Clock::now();
    peers_.push_back(std::move(host_peer));
    REXLOG_INFO("Online UDP transport targeting {}:{}", addr_str, port);
    return true;
  }

  void Close() override {
    if (sock_ != kInvalidSocket) {
      // Best-effort disconnect notice to connected peers: sent three times
      // (2026-12-20), since a lost single datagram left the others waiting
      // for the 15 s silence instead (a restart or quit goes away at once).
      for (int copy = 0; copy < 3; ++copy) {
        for (const Peer& peer : peers_) {
          SendControl(peer, kFlagDisconnect);
        }
      }
      CloseSocket(sock_);
      sock_ = kInvalidSocket;
    }
    peers_.clear();
    is_host_ = false;
  }

  bool IsOpen() const override { return sock_ != kInvalidSocket; }
  bool IsHost() const override { return is_host_; }
  std::string LastError() const override { return last_error_; }

  bool Send(PeerId peer_id, const uint8_t* data, size_t size, bool reliable) override {
    if (sock_ == kInvalidSocket || size > kMaxDatagram - kHeaderSize) return false;
    Peer* peer = FindPeer(peer_id);
    if (!peer) return false;
    return SendToPeer(*peer, data, size, reliable);
  }

  void Admit(PeerId peer_id, bool in) override {
    for (Peer& peer : peers_) {
      if (peer.id == peer_id) peer.admitted = in;
    }
  }

  void Broadcast(const uint8_t* data, size_t size, bool reliable, PeerId exclude) override {
    if (sock_ == kInvalidSocket || size > kMaxDatagram - kHeaderSize) return;
    for (Peer& peer : peers_) {
      if (peer.id == exclude || !peer.admitted) continue;
      SendToPeer(peer, data, size, reliable);
    }
  }

  void Poll(const EventCallback& cb) override {
    if (sock_ == kInvalidSocket) return;
    FlushShaped();
    const auto now = Clock::now();

    std::array<uint8_t, kMaxDatagram> buf{};
    for (int limit = 0; limit < 256; ++limit) {
      sockaddr_in from{};
      socklen_t from_len = sizeof(from);
      const auto n = recvfrom(sock_, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0,
                              reinterpret_cast<sockaddr*>(&from), &from_len);
      if (n <= 0) break;
      if (size_t(n) < kHeaderSize) continue;
      if (ReadLE32(buf.data()) != kWireMagic) continue;

      const uint8_t flags = buf[4];
      const uint16_t seq = ReadLE16(buf.data() + 6);
      const uint16_t ack = ReadLE16(buf.data() + 8);
      const uint16_t payload_len = ReadLE16(buf.data() + 10);
      if (kHeaderSize + payload_len > size_t(n)) continue;

      Peer* peer = FindPeerByAddr(from);
      if (!peer) {
        if (!is_host_ || (flags & kFlagDisconnect)) continue;
        Peer new_peer;
        new_peer.id = next_peer_id_++;
        new_peer.addr = from;
        new_peer.last_heard = now;
        peers_.push_back(std::move(new_peer));
        peer = &peers_.back();
        if (cb) {
          PeerEvent ev;
          ev.type = PeerEvent::Type::kConnected;
          ev.peer = peer->id;
          cb(ev);
        }
      }

      peer->last_heard = now;

      // Accept only ACKs within the sent window. A late duplicate can refer
      // to a packet already popped, including across the wrap from 65535 to 1.
      if (ack != 0 && peer->in_flight != 0) {
        const size_t acknowledged = ReliableDistance(peer->pending.front().seq, ack) + 1;
        if (acknowledged <= peer->in_flight) {
          peer->in_flight -= acknowledged;
          for (size_t i = 0; i < acknowledged; ++i) {
            peer->pending.pop_front();
          }
          FillReliableWindow(*peer);
        }
      }

      if (flags & kFlagDisconnect) {
        const PeerId gone = peer->id;
        RemovePeer(gone);
        if (cb) {
          PeerEvent ev;
          ev.type = PeerEvent::Type::kDisconnected;
          ev.peer = gone;
          ev.closed_by_peer = true;  // it said goodbye (Close())
          cb(ev);
        }
        continue;
      }

      if (flags & kFlagAckOnly) continue;

      if (flags & kFlagReliable) {
        ReceiveReliable(*peer, seq, buf.data() + kHeaderSize, payload_len, cb);
        continue;
      }

      if (cb && payload_len > 0) {
        PeerEvent ev;
        ev.type = PeerEvent::Type::kPacket;
        ev.peer = peer->id;
        ev.data = buf.data() + kHeaderSize;
        ev.size = payload_len;
        cb(ev);
      }
    }

    // Resend unacknowledged reliable packets and time out silent peers.
    std::vector<PeerId> timed_out;
    for (Peer& peer : peers_) {
      if (now - peer.last_heard > kPeerTimeout) {
        timed_out.push_back(peer.id);
        continue;
      }
      // Everything beyond the gap can already be waiting on the receiver.
      // Retry the head alone. Its ACK opens the window or exposes the next gap.
      if (peer.in_flight != 0) {
        PendingReliable& item = peer.pending.front();
        if (now - item.last_sent >= kResendInterval) {
          // Refresh the piggybacked ACK field before resending.
          WriteLE16(item.datagram.data() + 8, peer.last_recv_reliable_seq);
          RawSend(peer.addr, item.datagram.data(), item.datagram.size());
          item.last_sent = now;
        }
      }
    }
    for (PeerId id : timed_out) {
      RemovePeer(id);
      if (cb) {
        PeerEvent ev;
        ev.type = PeerEvent::Type::kDisconnected;
        ev.peer = id;
        cb(ev);
      }
    }
  }

 private:
  bool EnsureSocketsInit() {
#ifdef _WIN32
    static bool initialized = false;
    if (!initialized) {
      WSADATA wsa{};
      if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        last_error_ = "WSAStartup failed";
        return false;
      }
      initialized = true;
    }
#endif
    return true;
  }

  Peer* FindPeer(PeerId id) {
    for (Peer& p : peers_) {
      if (p.id == id) return &p;
    }
    return nullptr;
  }

  Peer* FindPeerByAddr(const sockaddr_in& addr) {
    for (Peer& p : peers_) {
      if (SameAddr(p.addr, addr)) return &p;
    }
    return nullptr;
  }

  void RemovePeer(PeerId id) {
    peers_.erase(std::remove_if(peers_.begin(), peers_.end(),
                                [id](const Peer& p) { return p.id == id; }),
                 peers_.end());
  }

  bool RawSend(const sockaddr_in& to, const uint8_t* data, size_t size) {
    const int lag = std::max(0, int(REXCVAR_GET(debug_net_lag_ms)));
    const int jitter = std::max(0, int(REXCVAR_GET(debug_net_jitter_ms)));
    const int loss = std::clamp(int(REXCVAR_GET(debug_net_loss_pct)), 0, 100);
    const int dup = std::clamp(int(REXCVAR_GET(debug_net_dup_pct)), 0, 100);
    const int spike_every = std::max(0, int(REXCVAR_GET(debug_net_spike_every_s)));
    if (!lag && !jitter && !loss && !dup && !spike_every && shaped_.empty()) return WireSend(to, data, size);
    const auto now = Clock::now();
    std::uniform_int_distribution<int> pct(0, 99);
    if (loss && pct(rng_) < loss) {
      ++shaped_dropped_;
      return true;  // "sent": the line lost it
    }
    // A freeze: from its start, everything waits until it ends.
    if (spike_every && next_spike_ == Clock::time_point{}) {
      next_spike_ = now + std::chrono::seconds(spike_every);  // the first one not at once
    }
    if (spike_every && now >= next_spike_) {
      spike_until_ = now + std::chrono::milliseconds(std::max(0, int(REXCVAR_GET(debug_net_spike_ms))));
      std::uniform_int_distribution<int> gap(spike_every * 500, spike_every * 1500);
      next_spike_ = now + std::chrono::milliseconds(gap(rng_));
    }
    for (int copy = 0; copy < ((dup && pct(rng_) < dup) ? 2 : 1); ++copy) {
      Shaped out;
      out.to = to;
      out.bytes.assign(data, data + size);
      int ms = lag;
      if (jitter) ms += std::uniform_int_distribution<int>(0, jitter)(rng_);
      out.due = std::max(now + std::chrono::milliseconds(ms), spike_until_);
      shaped_.push_back(std::move(out));
    }
    FlushShaped();
    return true;
  }

  // Shaped packets whose time has come go out (called on every send and Poll).
  void FlushShaped() {
    if (shaped_.empty()) return;
    const auto now = Clock::now();
    for (auto it = shaped_.begin(); it != shaped_.end();) {
      if (it->due <= now) {
        WireSend(it->to, it->bytes.data(), it->bytes.size());
        it = shaped_.erase(it);
      } else {
        ++it;
      }
    }
    if (now - shaped_told_ > std::chrono::seconds(30) && shaped_dropped_) {
      shaped_told_ = now;
      REXLOG_INFO("Network test: {} packets dropped on purpose so far, {} waiting", shaped_dropped_, shaped_.size());
    }
  }

  bool WireSend(const sockaddr_in& to, const uint8_t* data, size_t size) {
    const auto sent = sendto(sock_, reinterpret_cast<const char*>(data), int(size), 0,
                             reinterpret_cast<const sockaddr*>(&to), sizeof(to));
    return sent == static_cast<decltype(sent)>(size);
  }

  struct Shaped {
    sockaddr_in to{};
    std::vector<uint8_t> bytes;
    Clock::time_point due;
  };
  std::deque<Shaped> shaped_;
  std::mt19937 rng_{12345};
  Clock::time_point next_spike_{}, spike_until_{}, shaped_told_{};
  uint64_t shaped_dropped_ = 0;

  void SendControl(const Peer& peer, uint8_t flags) {
    std::array<uint8_t, kHeaderSize> hdr{};
    WriteLE32(hdr.data(), kWireMagic);
    hdr[4] = flags;
    hdr[5] = 0;
    WriteLE16(hdr.data() + 6, 0);
    WriteLE16(hdr.data() + 8, peer.last_recv_reliable_seq);
    WriteLE16(hdr.data() + 10, 0);
    RawSend(peer.addr, hdr.data(), hdr.size());
  }

  void ReceiveReliable(Peer& peer, uint16_t seq, const uint8_t* data, size_t size,
                       const EventCallback& cb) {
    uint16_t next = NextReliableSeq(peer.last_recv_reliable_seq);
    // Drop old duplicates and packets outside the sender's window. ACK even
    // duplicates so a lost ACK cannot hold the sender at the same gap.
    if (seq != 0 && ReliableDistance(next, seq) < kReliableWindow &&
        !peer.received.contains(seq)) {
      peer.received.emplace(seq, std::vector<uint8_t>(data, data + size));
    }
    while (auto packet = peer.received.extract(next)) {
      peer.last_recv_reliable_seq = next;
      next = NextReliableSeq(next);
      const auto& payload = packet.mapped();
      if (cb && !payload.empty()) {
        cb(PeerEvent{PeerEvent::Type::kPacket, peer.id, payload.data(), payload.size(), true});
      }
    }
    SendControl(peer, kFlagAckOnly);
  }

  void FillReliableWindow(Peer& peer) {
    while (peer.in_flight < kReliableWindow && peer.in_flight < peer.pending.size()) {
      PendingReliable& item = peer.pending[peer.in_flight++];
      item.seq = peer.next_reliable_seq;
      peer.next_reliable_seq = NextReliableSeq(item.seq);
      WriteLE16(item.datagram.data() + 6, item.seq);
      WriteLE16(item.datagram.data() + 8, peer.last_recv_reliable_seq);
      RawSend(peer.addr, item.datagram.data(), item.datagram.size());
      item.last_sent = Clock::now();
    }
  }

  bool SendToPeer(Peer& peer, const uint8_t* data, size_t size, bool reliable) {
    std::vector<uint8_t> dgram(kHeaderSize + size);
    WriteLE32(dgram.data(), kWireMagic);
    dgram[4] = reliable ? kFlagReliable : 0;
    dgram[5] = 0;
    WriteLE16(dgram.data() + 6, 0);  // assigned when a reliable packet enters the window
    WriteLE16(dgram.data() + 8, peer.last_recv_reliable_seq);
    WriteLE16(dgram.data() + 10, uint16_t(size));
    if (size > 0) std::memcpy(dgram.data() + kHeaderSize, data, size);

    if (!reliable) return RawSend(peer.addr, dgram.data(), dgram.size());
    peer.pending.push_back(PendingReliable{0, std::move(dgram), {}});
    FillReliableWindow(peer);
    return true;  // queued, including when the socket needs a retry
  }

  SocketHandle sock_ = kInvalidSocket;
  bool is_host_ = false;
  PeerId next_peer_id_ = 1;
  std::vector<Peer> peers_;
  std::string last_error_;
};

}  // namespace

std::unique_ptr<ITransport> CreateUdpTransport() { return std::make_unique<UdpTransport>(); }

}  // namespace net
