/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_XNET_H_
#define XENIA_NET_XNET_H_

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "xenia/net/packet_transport.h"
#include "xenia/net/xnet_association.h"

namespace xe::net {

// Winsock error codes, as the guest sees them.
inline constexpr uint32_t kWsaInterrupted = 10004;
inline constexpr uint32_t kWsaAccessDenied = 10013;
inline constexpr uint32_t kWsaInvalid = 10022;
inline constexpr uint32_t kWsaWouldBlock = 10035;
inline constexpr uint32_t kWsaAlready = 10037;
inline constexpr uint32_t kWsaMessageSize = 10040;
inline constexpr uint32_t kWsaAddressInUse = 10048;
inline constexpr uint32_t kWsaAddressNotAvailable = 10049;
inline constexpr uint32_t kWsaNetworkDown = 10050;
inline constexpr uint32_t kWsaConnectionAborted = 10053;
inline constexpr uint32_t kWsaConnectionReset = 10054;
inline constexpr uint32_t kWsaNoBuffers = 10055;
inline constexpr uint32_t kWsaIsConnected = 10056;
inline constexpr uint32_t kWsaNotConnected = 10057;
inline constexpr uint32_t kWsaShutdown = 10058;
inline constexpr uint32_t kWsaTimedOut = 10060;
inline constexpr uint32_t kWsaConnectionRefused = 10061;
inline constexpr uint32_t kWsaHostUnreachable = 10065;
inline constexpr uint32_t kWsaNoMore = 10102;
inline constexpr uint32_t kWsaSystemNotReady = 10091;

// What XNetGetConnectStatus reports for an address without a peer.
inline constexpr uint32_t kConnectStatusLost = 3;

// FD_* event bits.
inline constexpr uint32_t kStreamRead = 0x01;
inline constexpr uint32_t kStreamWrite = 0x02;
inline constexpr uint32_t kStreamAccept = 0x08;
inline constexpr uint32_t kStreamConnect = 0x10;
inline constexpr uint32_t kStreamClose = 0x20;

// Host byte order.
struct Endpoint {
  uint32_t address = 0;
  uint16_t port = 0;
  bool operator==(const Endpoint&) const = default;
};

// The error sendto fails a datagram to |destination| with before it binds or
// sends anything, 0 if the send goes on. |broadcast| is SO_BROADCAST.
uint32_t DatagramDestinationError(Endpoint destination, bool broadcast);

// The value of a BOOL or DWORD socket option: its first byte when |optlen| is
// under four, otherwise a big-endian DWORD.
uint32_t SocketOptionValue(const void* optval, uint32_t optlen);
// Stores a BOOL or DWORD socket option value the same way and sets |optlen| to
// the bytes written.
void StoreSocketOptionValue(void* optval, uint32_t& optlen, uint32_t value);

// XNetStartupParams as the guest lays them out.
inline constexpr size_t kStartupParamsSize = 13;
using StartupParams = std::array<uint8_t, kStartupParamsSize>;
// What XNet runs with for the parameters a title passed, none when empty. Zero
// fields take xam's defaults and the others are clamped to its limits.
StartupParams NormalizeStartupParams(std::span<const uint8_t> params);

// XNetQosListen flags.
inline constexpr uint32_t kQosListenEnable = 0x01;
inline constexpr uint32_t kQosListenDisable = 0x02;
inline constexpr uint32_t kQosListenSetData = 0x04;
inline constexpr uint32_t kQosListenRelease = 0x10;
// The most data a host answers QoS probes with.
inline constexpr size_t kQosDataLimit = 256;

struct QosTarget {
  secure::Address address{};
  KeyId id{};
  Key key{};
};

struct QosResult {
  bool contacted = false;
  bool disabled = false;
  std::vector<uint8_t> data;
};

// What a host answers QoS probes for a key with.
struct QosListening {
  bool enabled = false;
  std::vector<uint8_t> data;
  bool operator==(const QosListening&) const = default;
};

// What probing a host that listens with |listening|, null for none, finds.
QosResult QosAnswer(const QosListening* listening);

struct Peer {
  // The XNADDR the peer was first mapped by.
  secure::Address address{};
  KeyId key_id{};
  uint32_t secure_address = 0;
};

// A guest UDP or VDP socket bound to an XNet port. Errors are Winsock
// codes.
class XNetPort {
 public:
  static constexpr uint32_t kWaitForever = UINT32_MAX;

  virtual ~XNetPort() = default;
  virtual uint16_t port() const = 0;
  virtual void Close() = 0;
  // Size of the next datagram, 0 if none is queued.
  virtual size_t PendingBytes() const = 0;
  // A receive would return without waiting.
  virtual bool Readable() const = 0;
  // Runs on any thread when a datagram arrives at an empty queue or the LAN
  // goes down, and right away if already Readable(). It must not call back
  // into XNet.
  virtual void SetReadyCallback(std::function<void()> callback) = 0;
  virtual int Send(Endpoint destination, std::span<const uint8_t> data,
                   uint32_t& error) = 0;
  // Waits up to |wait_ms| for a datagram, 0 returns right away.
  virtual int Receive(std::span<uint8_t> buffer, bool peek, Endpoint& source,
                      uint32_t wait_ms, uint32_t& error) = 0;
};

// Whether a TCP port can have more than one stream. SO_REUSEADDR lets a stream
// bind a port others hold, unless one of them has SO_EXCLUSIVEADDRUSE.
enum class PortSharing { kNone, kReuse, kExclusive };

// A guest TCP socket on XNet. Errors are Winsock codes. Calls that take
// |wait_ms| wait up to that long to make progress. With 0 they fail with
// kWsaWouldBlock rather than wait.
class XNetStream {
 public:
  static constexpr uint32_t kWaitForever = UINT32_MAX;

  virtual ~XNetStream() = default;
  // 0 until bound.
  virtual uint16_t port() const = 0;
  // Where a connection leads.
  virtual std::optional<Endpoint> peer() const = 0;
  // Port 0 picks a free one.
  virtual uint32_t Bind(uint16_t port,
                        PortSharing sharing = PortSharing::kNone) = 0;
  // Connections go to the stream created first of those that share the port.
  virtual uint32_t Listen(int backlog) = 0;
  virtual std::unique_ptr<XNetStream> Accept(Endpoint& peer, uint32_t wait_ms,
                                             uint32_t& error) = 0;
  // Binds an unbound stream first. A connect still under way fails with
  // kWsaAlready when called again and one that finished fails with
  // kWsaIsConnected.
  virtual uint32_t Connect(Endpoint destination, uint32_t wait_ms) = 0;
  // Returns how much of |data| was queued.
  virtual int Send(std::span<const uint8_t> data, uint32_t wait_ms,
                   uint32_t& error) = 0;
  // Returns 0 once the peer finished sending.
  virtual int Receive(std::span<uint8_t> buffer, bool peek, uint32_t wait_ms,
                      uint32_t& error) = 0;
  // Winsock's SD_RECEIVE, SD_SEND or SD_BOTH.
  virtual uint32_t Shutdown(int how) = 0;
  // The connection finishes in the background, or ends with a reset when
  // |abort| is set or data was left unread. Calls on other threads return
  // kWsaInterrupted.
  virtual void Close(bool abort) = 0;
  virtual size_t PendingBytes() const = 0;
  // What select() reports: data, the peer's end or a connection to accept;
  // room to send on a connection; a connect that failed.
  virtual bool Readable() const = 0;
  virtual bool Writable() const = 0;
  virtual bool Failed() const = 0;
  // Runs with the kStream* events that happened and right away with those
  // that already hold. It must not call back into XNet.
  virtual void SetReadyCallback(
      std::function<void(uint32_t events)> callback) = 0;
};

// A protocol beside XNet's own, in records after a zero SPI that XNet doesn't
// know. XNet calls it with XNet locked, mostly on its worker. It must not call
// back into XNet.
class XNetService {
 public:
  struct Context {
    // The machine this console's frames come from.
    secure::Mac machine{};
    bool online = false;
    uint64_t now_ms = 0;
    // Frames to send once the call returns.
    std::vector<secure::Frame>& outbound;
    // What this console answers QoS probes with, by key.
    const std::map<KeyId, QosListening>& qos_listens;
    secure::PacketTransport& transport;
  };

  virtual ~XNetService() = default;
  // False for a frame that isn't one of this service's records.
  virtual bool Receive(const Context& context, const secure::Frame& frame) = 0;
  virtual void Tick(const Context& context) = 0;
  // Answers a QoS lookup of |target| in place of its host, which the lookup
  // then doesn't probe.
  virtual bool AnswerQos(const Context& context, const QosTarget& target,
                         QosResult& result) {
    return false;
  }
  // XNet dropped everything it had.
  virtual void Reset() = 0;
  // The LAN went down for good, also before the service was added.
  virtual void Stop() = 0;
};

// A publisher's server that titles reach through Live, served in-process in
// its place.
class TitleServer {
 public:
  // One of the title's sockets, as the server sees it.
  class Client {
   public:
    virtual ~Client() = default;
    // Sends from the server's |port|, or nothing once the socket closed.
    virtual void Send(uint16_t port, std::span<const uint8_t> datagram) = 0;
  };

  virtual ~TitleServer() = default;
  // The name of the title it serves, for logs.
  virtual std::string_view name() const = 0;
  // What |client| sent to the server's |port|, on the thread sending it with
  // XNet unlocked.
  virtual void Receive(const std::shared_ptr<Client>& client, uint16_t port,
                       std::span<const uint8_t> datagram) = 0;
};

// One console's XNet: its keys, the peers it mapped to secure addresses and
// the secure associations with them, run over a packet transport. Methods are
// thread safe. Secure addresses are opaque handles in 0.0.0.0/8 that the guest
// passes to socket calls in place of a peer's IP. This console's own XNADDR
// maps to 127.0.0.1.
class XNet {
 public:
  // Fills in |association|'s identity and credential.
  XNet(uint32_t address, std::shared_ptr<secure::PacketTransport> transport,
       secure::AssociationConfig association);
  ~XNet();

  // This console's XNADDR.
  const secure::Address& identity() const { return identity_; }
  // The XNADDR with the online fields filled in, which names this console
  // while it is online.
  const secure::Address& online_identity() const { return online_identity_; }
  const secure::PacketTransport& transport() const;
  static uint64_t MachineId(const secure::Address& address);

  // Online peer keys only map and connect while this console is online, and
  // while online it names itself by its online identity. Going offline retires
  // their peers and ends lookups of online hosts. Returns whether the state
  // changed.
  bool SetOnline(bool online);
  bool online() const;

  static void CreateSystemLinkKey(KeyId& id, Key& key, bool cross_platform);
  // A key of the online peer type, as a Live session's host gets.
  static void CreateOnlineKey(KeyId& id, Key& key);
  uint32_t RegisterKey(const KeyId& id, const Key& key);
  uint32_t UnregisterKey(const KeyId& id);
  // Puts |new_id| in place of |old_id|, as a migrated session does. Its
  // peers, associations and connections carry on under the new key.
  uint32_t ReplaceKey(const KeyId& old_id, const KeyId& new_id,
                      const Key& new_key);
  // Unregisters |old_id| and moves its peers, associations and connections to
  // |new_id|, which is registered already. Its QoS listener moves too unless
  // |new_id| has its own.
  uint32_t ReplaceKey(const KeyId& old_id, const KeyId& new_id);
  bool GetKey(const KeyId& id, Key& key) const;

  uint32_t Map(const secure::Address& address, const KeyId& id,
               uint32_t& secure);
  uint32_t Reverse(uint32_t secure, secure::Address& address, KeyId& id) const;
  // Maps |server|, a publisher's server titles reach through Live, to a secure
  // address for |service_id|.
  uint32_t MapServer(uint32_t server, uint32_t service_id, uint32_t& secure);
  // The internet address of the title server mapped to |secure|.
  std::optional<uint32_t> Server(uint32_t secure) const;
  // Datagrams to the title server at |server| go to |title_server| from now
  // on, rather than to the internet.
  void ServeTitle(uint32_t server, std::shared_ptr<TitleServer> title_server);
  bool Serves(uint32_t server) const;
  // Releases a peer or title server address.
  uint32_t Unmap(uint32_t secure);
  uint32_t Connect(uint32_t secure);
  uint32_t ConnectStatus(uint32_t secure) const;
  std::vector<Peer> peers() const;

  // Sets what this console answers QoS probes for a registered key with.
  uint32_t QosListen(const KeyId& id, uint32_t flags,
                     std::span<const uint8_t> data);
  // Asks the host of each target for the data it listens with. |done| runs
  // once per target with XNet locked and must not call back into it. It runs
  // before this returns for a target that isn't probed, such as this console's
  // own address, otherwise on the worker or in SetOnline. |tag| must not name
  // a lookup still running.
  void QosLookup(
      uint32_t tag, std::vector<QosTarget> targets,
      std::function<void(size_t target, const QosResult& result)> done);
  // No |done| of the lookup runs after this returns.
  void CancelQos(uint32_t tag);

  // Runs |service| beside XNet's own protocols until XNet is gone.
  void AddService(std::shared_ptr<XNetService> service);
  // The keys of the title's broadcasts.
  const secure::ProtectionKeys& broadcast_keys() const { return broadcast_; }
  uint32_t mtu() const { return mtu_; }

  // Moves cross-platform frames to UDP |port|, 3074 for 0. Without
  // cross-platform System Link it is only remembered.
  uint32_t SetSystemLinkPort(uint16_t port);
  uint16_t system_link_port() const;
  // The port SetSystemLinkPort moves to, none for a reserved one.
  static std::optional<uint16_t> ResolveSystemLinkPort(uint16_t port);
  bool cross_platform() const;

  // Whether broadcasts came from older or newer builds of this title, as
  // secure::kBroadcastVersion* bits, cleared by |reset|.
  uint32_t BroadcastVersionStatus(bool reset);

  // Port 0 picks a free one.
  std::unique_ptr<XNetPort> Bind(uint16_t port, bool vdp, uint32_t& error);
  // An unbound TCP socket. TCP ports are apart from UDP and VDP ones.
  std::unique_ptr<XNetStream> CreateStream(uint32_t& error);
  // Hands a guest that runs its own network stack, such as an emulated
  // console, every Ethernet frame that arrives, before this XNet reads
  // it. |receive| runs on the worker, maybe once more after it is replaced,
  // and must not call back into XNet. None stops it.
  void SetFrameReceiver(std::function<void(std::span<const uint8_t>)> receive);
  // Queues an Ethernet frame to go out as it is. Fails with kWsaNetworkDown
  // once the LAN is down and with kWsaNoBuffers when the frame doesn't fit
  // the MTU or too many wait.
  uint32_t SendFrame(std::span<const uint8_t> frame);
  // Drops every key, peer, association and QoS listener, ends every QoS
  // lookup, resets every service and closes every bound port and stream.
  void Reset();

 private:
  struct State;
  class Port;
  class Stream;

  secure::Address identity_{};
  secure::Address online_identity_{};
  secure::ProtectionKeys broadcast_{};
  uint32_t mtu_ = 0;
  // Shared with the bound ports and streams, which can outlive this.
  std::shared_ptr<State> state_;
};

}  // namespace xe::net

#endif  // XENIA_NET_XNET_H_
