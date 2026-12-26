#include "gateway.hpp"

#include "order_check.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <liburing.h>
#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <variant>

namespace mex
{
namespace
{

constexpr std::uint64_t kFirstSeq = 1;

// io_uring ring size. A connection queues about a recv, a send, and two cancels
// per loop iteration, so the SQ seldom fills before the next submit; GetSqe
// submits early when it does.
constexpr std::uint64_t kSqesPerConnection = 4;
constexpr std::uint64_t kSpareSqes = 2;        // accept and the final cancel
constexpr std::uint64_t kMaxSqEntries = 32768; // IORING_MAX_ENTRIES
constexpr std::uint32_t kCqPerSq = 2;          // room for a burst of accepts

// The SINGLE_ISSUER ring starts disabled, so that the gateway thread, not the
// thread that opens it, becomes its issuer. COOP_TASKRUN with TASKRUN_FLAG
// avoids interrupting the loop to post completions and lets peek enter the
// kernel only when task work is pending.
constexpr std::uint32_t kRingFlags =
    IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_R_DISABLED | IORING_SETUP_COOP_TASKRUN |
    IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_CQSIZE | IORING_SETUP_CLAMP;

constexpr std::uint32_t kCqeBatch = 64;
constexpr std::size_t kDrainBatch = 64;
constexpr std::uint32_t kInvalidSlot = ~std::uint32_t{0};
constexpr SessionId kInvalidSession = ~SessionId{0};
constexpr std::uint64_t kGoldenRatio = 0x9E3779B97F4A7C15ULL;

struct Completion
{
  std::uint64_t user_data_ = 0;
  std::int32_t result_ = 0;
  std::uint32_t flags_ = 0;
};

[[nodiscard]] constexpr std::uint64_t Mix64(std::uint64_t p_value)
{
  std::uint64_t hash = p_value;
  hash = (hash ^ (hash >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  hash = (hash ^ (hash >> 27U)) * 0x94D049BB133111EBULL;
  return hash ^ (hash >> 31U);
}

[[nodiscard]] std::uint64_t HashName(const wire::Name &p_name)
{
  std::uint64_t lo = 0;
  std::uint64_t hi = 0;
  std::memcpy(&lo, p_name.data(), sizeof(lo));
  std::memcpy(&hi, p_name.data() + sizeof(lo), sizeof(hi));
  return Mix64(lo ^ (hi * kGoldenRatio));
}

[[nodiscard]] constexpr std::uint64_t HashSymbol(wire::SymbolId p_symbol_id)
{
  return (std::uint64_t{p_symbol_id} * kGoldenRatio) >> 32U;
}

// After Stop(): how long Run() waits for cancelled I/O before it gives up.
constexpr std::uint32_t kStopWaits = 100;
constexpr long kStopWaitNanoseconds = 10'000'000;

// io_uring user data: the operation, the slot generation, and the slot index.
// The listener's accept and the cancels use slot 0, generation 0.
enum class Op : std::uint8_t
{
  Accept = 0,
  Recv,
  Send,
  Cancel,
};

constexpr std::uint32_t kGenerationBits = 24;
constexpr std::uint32_t kGenerationMask = (std::uint32_t{1} << kGenerationBits) - 1;
constexpr std::uint32_t kOpShift = 56;
constexpr std::uint32_t kGenerationShift = 32;

[[nodiscard]] constexpr std::uint64_t UserData(Op p_op, std::uint32_t p_generation,
                                               std::uint32_t p_index)
{
  return (std::uint64_t{static_cast<std::uint8_t>(p_op)} << kOpShift) |
         (std::uint64_t{p_generation & kGenerationMask} << kGenerationShift) | p_index;
}

[[nodiscard]] constexpr Op OpOf(std::uint64_t p_user_data)
{
  return static_cast<Op>(p_user_data >> kOpShift);
}

[[nodiscard]] constexpr std::uint32_t GenerationOf(std::uint64_t p_user_data)
{
  return static_cast<std::uint32_t>(p_user_data >> kGenerationShift) & kGenerationMask;
}

[[nodiscard]] constexpr std::uint32_t IndexOf(std::uint64_t p_user_data)
{
  return static_cast<std::uint32_t>(p_user_data);
}

// True for the last completion of an operation; a multishot accept posts many.
[[nodiscard]] bool IsFinal(std::uint64_t p_user_data, std::uint32_t p_flags)
{
  switch (OpOf(p_user_data))
  {
  case Op::Accept:
    return (p_flags & IORING_CQE_F_MORE) == 0;
  case Op::Recv:
  case Op::Send:
    return true;
  case Op::Cancel:
    return false; // not counted in Gateway::uring_ops_
  }
  return false;
}

// A transient result: the same operation is submitted again.
[[nodiscard]] bool IsRetry(std::int32_t p_result)
{
  return p_result == -EAGAIN || p_result == -EINTR;
}

// An SQE; if the SQ is full, submits it first. With SUBMIT_ALL the kernel
// consumes every queued SQE, so the retry finds a free one.
[[nodiscard]] io_uring_sqe *GetSqe(io_uring *p_ring)
{
  io_uring_sqe *sqe = io_uring_get_sqe(p_ring);
  if (sqe == nullptr)
  {
    static_cast<void>(io_uring_submit(p_ring));
    sqe = io_uring_get_sqe(p_ring);
  }
  contract_assert(sqe != nullptr);
  return sqe;
}

[[nodiscard]] std::unexpected<std::string> SystemError(std::string_view p_what)
{
  return std::unexpected(std::format("{}: {}", p_what, std::system_category().message(errno)));
}

[[nodiscard]] bool WouldBlock(int p_errno) { return p_errno == EAGAIN || p_errno == EWOULDBLOCK; }

} // namespace

UniqueRing::UniqueRing() = default;

UniqueRing::~UniqueRing() { Reset(); }

UniqueRing::UniqueRing(UniqueRing &&p_other) noexcept : ring_(std::move(p_other.ring_)) {}

UniqueRing &UniqueRing::operator=(UniqueRing &&p_other) noexcept
{
  if (this != &p_other)
  {
    Reset();
    ring_ = std::move(p_other.ring_);
  }
  return *this;
}

std::expected<UniqueRing, int> UniqueRing::Create(std::uint32_t p_sq_entries,
                                                  std::uint32_t p_cq_entries, std::uint32_t p_flags)
{
  auto ring = std::make_unique<io_uring>();
  io_uring_params params{};
  params.flags = p_flags;
  params.cq_entries = p_cq_entries;
  // The thread that creates a ring stays linked to it until that thread ends.
  // When the ring is destroyed, the kernel interrupts every linked thread with
  // task work, so a blocking call with a timeout in that thread fails with
  // EINTR. A short-lived thread creates the ring, so that no caller is linked.
  int result = 0;
  std::jthread{[&] { result = io_uring_queue_init_params(p_sq_entries, ring.get(), &params); }}
      .join();
  if (result < 0)
  {
    return std::unexpected(-result);
  }
  UniqueRing owner{};
  owner.ring_ = std::move(ring);
  return owner;
}

void UniqueRing::Reset()
{
  if (ring_ != nullptr)
  {
    io_uring_queue_exit(ring_.get());
    ring_.reset();
  }
}

UniqueFd &UniqueFd::operator=(UniqueFd &&p_other) noexcept
{
  if (this != &p_other)
  {
    Reset();
    fd_ = std::exchange(p_other.fd_, -1);
  }
  return *this;
}

void UniqueFd::Reset()
{
  if (fd_ >= 0)
  {
    ::close(fd_);
    fd_ = -1;
  }
}

std::expected<TcpListener, std::string> OpenTcpListener(const std::string &p_address,
                                                        std::uint16_t p_port)
{
  TcpListener listener{};
  listener.fd_ = UniqueFd{::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  if (!listener.fd_.IsOpen())
  {
    return SystemError("socket");
  }
  const int one = 1;
  if (::setsockopt(listener.fd_.Get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
  {
    return SystemError("setsockopt SO_REUSEADDR");
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(p_port);
  if (::inet_pton(AF_INET, p_address.c_str(), &address.sin_addr) != 1)
  {
    return std::unexpected(std::format("bad listen address {}", p_address));
  }
  // The socket API takes every address family through sockaddr.
  if (::bind(listener.fd_.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) !=
      0)
  {
    return SystemError(std::format("bind {}:{}", p_address, p_port));
  }
  if (::listen(listener.fd_.Get(), SOMAXCONN) != 0)
  {
    return SystemError("listen");
  }
  socklen_t length = sizeof(address);
  if (::getsockname(listener.fd_.Get(), reinterpret_cast<sockaddr *>(&address), &length) != 0)
  {
    return SystemError("getsockname");
  }
  listener.port_ = ntohs(address.sin_port);

  return listener;
}

std::expected<GatewaySockets, std::string> OpenGatewaySockets(const GatewayConfig &p_config)
{
  auto listener = OpenTcpListener(p_config.listen_address_, p_config.port_);
  if (!listener.has_value())
  {
    return std::unexpected(std::move(listener.error()));
  }
  const std::uint64_t wanted =
      std::min(kSqesPerConnection * p_config.max_connections_ + kSpareSqes, kMaxSqEntries);
  const auto sq_entries = static_cast<std::uint32_t>(std::bit_ceil(wanted));
  auto ring = UniqueRing::Create(sq_entries, kCqPerSq * sq_entries, kRingFlags);
  if (!ring.has_value())
  {
    return std::unexpected(
        std::format("io_uring_queue_init: {}", std::system_category().message(ring.error())));
  }
  return GatewaySockets{
      .listener_ = std::move(listener->fd_), .ring_ = std::move(*ring), .port_ = listener->port_};
}

struct Gateway::RouteSlot
{
  wire::SymbolId symbol_id_ = 0;
  std::uint32_t route_index_ = kInvalidSlot;
};

struct Gateway::Connection
{
  UniqueFd fd_{};
  std::optional<SessionId> session_{};
  std::size_t read_size_ = 0;
  std::size_t send_begin_ = 0; // unsent bytes are [send_begin_, send_end_)
  std::size_t send_end_ = 0;
  bool pending_flush_ = false; // the index is in Gateway::pending_flush_
  // While recv_in_flight_ the kernel writes the free tail of
  // read_buffers_; while send_in_flight_ it reads send_buffers_ from send_begin_.
  std::uint32_t generation_ = 0; // in the user data of this slot's operations
  bool recv_in_flight_ = false;
  bool send_in_flight_ = false;
};

Gateway::Gateway(const Config &p_config, GatewaySockets p_sockets,
                 std::span<const EngineQueues> p_queues)
    : routes_(p_config.symbols_),
      route_mask_(std::bit_ceil(std::max<std::size_t>(2, 4 * p_config.symbols_.size())) - 1),
      session_configs_(p_config.sessions_),
      session_mask_(std::bit_ceil(std::max<std::size_t>(2, 2 * p_config.sessions_.size())) - 1),
      sessions_(p_config.sessions_.size()), queues_(p_queues.begin(), p_queues.end()),
      connections_(std::make_unique<Connection[]>(p_config.gateway_.max_connections_)),
      read_buffers_(std::make_unique_for_overwrite<std::byte[]>(
          std::size_t{p_config.gateway_.max_connections_} * kReadBufferSize)),
      send_buffers_(std::make_unique_for_overwrite<std::byte[]>(
          std::size_t{p_config.gateway_.max_connections_} * kSendBufferSize)),
      sockets_(std::move(p_sockets))
{
  std::ranges::sort(routes_, {}, &SymbolConfig::symbol_id_);
  route_index_ = std::make_unique<RouteSlot[]>(route_mask_ + 1);
  for (std::uint32_t index = 0; index < routes_.size(); ++index)
  {
    contract_assert(routes_[index].engine_ < queues_.size());
    std::size_t slot =
        static_cast<std::size_t>(HashSymbol(routes_[index].symbol_id_)) & route_mask_;
    while (route_index_[slot].route_index_ != kInvalidSlot)
    {
      slot = (slot + 1) & route_mask_;
    }
    route_index_[slot] = {.symbol_id_ = routes_[index].symbol_id_, .route_index_ = index};
  }
  session_index_ = std::make_unique_for_overwrite<SessionId[]>(session_mask_ + 1);
  std::fill_n(session_index_.get(), session_mask_ + 1, kInvalidSession);
  for (SessionId id = 0; id < session_configs_.size(); ++id)
  {
    std::size_t slot =
        static_cast<std::size_t>(HashName(session_configs_[id].session_name_)) & session_mask_;
    while (session_index_[slot] != kInvalidSession)
    {
      slot = (slot + 1) & session_mask_;
    }
    session_index_[slot] = id;
  }
  const std::uint32_t max_connections = p_config.gateway_.max_connections_;
  free_connections_.reserve(max_connections);
  for (std::uint32_t index = max_connections; index > 0; --index)
  {
    free_connections_.push_back(index - 1);
  }
  pending_flush_.reserve(max_connections);
  uring_cq_entries_ = sockets_.ring_.Get()->cq.ring_entries;
}

Gateway::~Gateway() = default;

std::span<std::byte> Gateway::ReadBuffer(std::uint32_t p_index)
{
  return {read_buffers_.get() + std::size_t{p_index} * kReadBufferSize, kReadBufferSize};
}

std::span<std::byte> Gateway::SendBuffer(std::uint32_t p_index)
{
  return {send_buffers_.get() + std::size_t{p_index} * kSendBufferSize, kSendBufferSize};
}

const SymbolConfig *Gateway::FindRoute(wire::SymbolId p_symbol_id) const
{
  std::size_t slot = static_cast<std::size_t>(HashSymbol(p_symbol_id)) & route_mask_;
  while (true)
  {
    const RouteSlot &entry = route_index_[slot];
    if (entry.route_index_ == kInvalidSlot)
    {
      return nullptr;
    }
    if (entry.symbol_id_ == p_symbol_id)
    {
      return &routes_[entry.route_index_];
    }
    slot = (slot + 1) & route_mask_;
  }
}

std::optional<SessionId> Gateway::FindSession(const wire::Name &p_name) const
{
  std::size_t slot = static_cast<std::size_t>(HashName(p_name)) & session_mask_;
  while (true)
  {
    const SessionId id = session_index_[slot];
    if (id == kInvalidSession)
    {
      return std::nullopt;
    }
    if (session_configs_[id].session_name_ == p_name)
    {
      return id;
    }
    slot = (slot + 1) & session_mask_;
  }
}

void Gateway::Run()
{
  StartUring();
  while (!stop_.load(std::memory_order_relaxed))
  {
    PollOnce();
  }
  StopUring();
}

void Gateway::Stop() { stop_.store(true, std::memory_order_relaxed); }

std::uint64_t Gateway::DroppedReports() const
{
  return dropped_reports_.load(std::memory_order_relaxed);
}

void Gateway::PollOnce()
{
  PollUring();
  DrainOutbound();
  FlushPending();
}

void Gateway::Adopt(UniqueFd p_fd)
{
  if (free_connections_.empty())
  {
    return;
  }
  const int one = 1;
  if (::setsockopt(p_fd.Get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0)
  {
    return;
  }
  const std::uint32_t index = free_connections_.back();
  Connection &connection = connections_[index];
  free_connections_.pop_back();
  connection.fd_ = std::move(p_fd);
  connection.generation_ = (connection.generation_ + 1) & kGenerationMask;
  ArmRecv(index);
}

void Gateway::ProcessFrames(std::uint32_t p_index)
{
  Connection &connection = connections_[p_index];
  const std::span<std::byte> read_buf = ReadBuffer(p_index);
  std::size_t offset = 0;
  while (connection.fd_.IsOpen())
  {
    const auto result =
        wire::VisitClientFrame(read_buf.first(connection.read_size_).subspan(offset),
                               [this, p_index, &connection]<typename M>(const M &p_message)
                               {
                                 if constexpr (std::is_same_v<M, wire::Logon>)
                                 {
                                   if (!connection.session_.has_value())
                                   {
                                     OnLogon(p_index, p_message);
                                   }
                                   else
                                   {
                                     Close(p_index); // a second Logon on a logged-on connection
                                   }
                                 }
                                 else if (!connection.session_.has_value())
                                 {
                                   Close(p_index); // the first frame must be a Logon
                                 }
                                 else
                                 {
                                   OnOrder(*connection.session_, p_message);
                                 }
                               });
    if (result.status_ == wire::DecodeStatus::NeedMore)
    {
      break;
    }
    if (result.status_ == wire::DecodeStatus::Malformed)
    {
      Close(p_index);
      return;
    }
    offset += result.frame_size_;
  }
  if (!connection.fd_.IsOpen())
  {
    return;
  }
  const std::size_t remaining = connection.read_size_ - offset;
  if (remaining > 0)
  {
    std::memmove(read_buf.data(), read_buf.data() + offset, remaining);
  }
  connection.read_size_ = remaining;
}

void Gateway::OnLogon(std::uint32_t p_index, const wire::Logon &p_logon)
{
  const std::optional<SessionId> found = FindSession(p_logon.session_name_);
  std::optional<wire::Reason> reason{};
  if (!found.has_value() || session_configs_[*found].token_ != p_logon.token_)
  {
    reason = wire::Reason::BadCredentials;
  }
  else if (sessions_[*found].connection_.has_value())
  {
    reason = wire::Reason::AlreadyLoggedOn;
  }
  if (reason.has_value())
  {
    if (Append(p_index, kFirstSeq, wire::LogonReject{.reason_ = *reason}))
    {
      SubmitSend(p_index);
    }
    Close(p_index);
    return;
  }
  const SessionId session_id = *found;
  sessions_[session_id] = Session{.connection_ = p_index, .next_seq_ = kFirstSeq};
  connections_[p_index].session_ = session_id;
  SendToSession(session_id, wire::LogonAck{});
}

template <typename O> void Gateway::OnOrder(SessionId p_session, const O &p_order)
{
  const SymbolConfig *const route = FindRoute(p_order.symbol_id_);
  if (route == nullptr)
  {
    SendToSession(p_session, RejectOf(p_order, wire::Reason::UnknownSymbol));
    return;
  }
  if (const std::optional<wire::Reason> reason = Check(*route, p_order); reason.has_value())
  {
    SendToSession(p_session, RejectOf(p_order, *reason));
    return;
  }
  // A command that is not queued takes no place in the order.
  const OpNumber next_op{last_op_.value_ + 1};
  const bool pushed = queues_[route->engine_].inbound_.TryPushWith(
      [next_op, p_session, slot = route->slot_, &p_order](Command &p_slot)
      {
        p_slot.op_number_ = next_op;
        p_slot.session_id_ = p_session;
        p_slot.symbol_slot_ = slot;
        p_slot.order_.template emplace<O>(p_order);
      });
  if (!pushed)
  {
    SendToSession(p_session, RejectOf(p_order, wire::Reason::SystemBusy));
    return;
  }
  last_op_ = next_op;
}

void Gateway::DrainOutbound()
{
  for (const EngineQueues &queues : queues_)
  {
    // At most one ring's worth per pass, so a busy engine cannot starve the sockets.
    std::size_t remaining = queues.outbound_.Capacity();
    const std::size_t chunk =
        std::min(kDrainBatch, std::max<std::size_t>(1, queues.outbound_.Capacity() / 4));
    while (remaining > 0)
    {
      const std::size_t limit = std::min(remaining, chunk);
      const std::size_t count = queues.outbound_.ConsumeBatch(
          limit,
          [this](const Report &p_report)
          {
            std::visit([this, session = p_report.session_id_](const auto &p_message)
                       { SendToSession(session, p_message); }, p_report.report_);
          });
      if (count < limit)
      {
        break;
      }
      remaining -= count;
    }
  }
}

template <typename M> void Gateway::SendToSession(SessionId p_session, const M &p_message)
{
  contract_assert(p_session < sessions_.size());
  Session &session = sessions_[p_session];
  if (!session.connection_.has_value())
  {
    // Single writer, so a load and a store are enough.
    dropped_reports_.store(dropped_reports_.load(std::memory_order_relaxed) + 1,
                           std::memory_order_relaxed);
    return;
  }
  const std::uint32_t index = *session.connection_;
  if (!Append(index, session.next_seq_, p_message))
  {
    Close(index); // slow consumer
    return;
  }
  ++session.next_seq_;
}

template <typename M>
bool Gateway::Append(std::uint32_t p_index, std::uint64_t p_seq, const M &p_message)
{
  constexpr std::size_t kSize = wire::kFrameSize<M>;
  Connection &connection = connections_[p_index];
  if (kSendBufferSize - connection.send_end_ < kSize)
  {
    if (!MakeRoom(p_index))
    {
      return false;
    }
    if (kSendBufferSize - connection.send_end_ < kSize)
    {
      return false;
    }
  }
  static_cast<void>(
      wire::Encode(p_seq, p_message, SendBuffer(p_index).subspan(connection.send_end_)));
  connection.send_end_ += kSize;
  MarkPendingFlush(p_index);
  return true;
}

void Gateway::MarkPendingFlush(std::uint32_t p_index)
{
  Connection &connection = connections_[p_index];
  // Close does not clear pending_flush_, so an index is in the list at most once.
  if (!connection.pending_flush_)
  {
    connection.pending_flush_ = true;
    pending_flush_.push_back(p_index);
  }
}

bool Gateway::MakeRoom(std::uint32_t p_index)
{
  Connection &connection = connections_[p_index];
  // A send in flight means the socket buffer was full when the kernel tried
  // it, and its bytes must stay where they are.
  if (!connection.send_in_flight_ && !Write(p_index))
  {
    return false;
  }
  if (!connection.send_in_flight_)
  {
    Compact(p_index);
  }
  return true;
}

void Gateway::Compact(std::uint32_t p_index)
{
  Connection &connection = connections_[p_index];
  const std::size_t remaining = connection.send_end_ - connection.send_begin_;
  if (remaining > 0 && connection.send_begin_ > 0)
  {
    const std::span<std::byte> send_buf = SendBuffer(p_index);
    std::memmove(send_buf.data(), send_buf.data() + connection.send_begin_, remaining);
  }
  connection.send_end_ = remaining;
  connection.send_begin_ = 0;
}

bool Gateway::Write(std::uint32_t p_index)
{
  Connection &connection = connections_[p_index];
  const std::span<std::byte> send_buf = SendBuffer(p_index);
  while (connection.send_begin_ < connection.send_end_)
  {
    const std::span<const std::byte> unsent =
        send_buf.subspan(connection.send_begin_, connection.send_end_ - connection.send_begin_);
    const ssize_t sent = ::send(connection.fd_.Get(), unsent.data(), unsent.size(), MSG_NOSIGNAL);
    if (sent < 0 && errno == EINTR)
    {
      continue;
    }
    if (sent < 0 && WouldBlock(errno))
    {
      return true;
    }
    if (sent <= 0)
    {
      Close(p_index);
      return false;
    }
    connection.send_begin_ += static_cast<std::size_t>(sent);
  }
  connection.send_begin_ = 0;
  connection.send_end_ = 0;
  return true;
}

void Gateway::FlushPending()
{
  for (const std::uint32_t index : pending_flush_)
  {
    Connection &connection = connections_[index];
    connection.pending_flush_ = false;
    if (connection.fd_.IsOpen())
    {
      SubmitSend(index);
    }
  }
  pending_flush_.clear();
}

void Gateway::Close(std::uint32_t p_index)
{
  Connection &connection = connections_[p_index];
  if (!connection.fd_.IsOpen())
  {
    return;
  }
  // Orders stay with the session (no cancel-on-disconnect in v1).
  if (connection.session_.has_value())
  {
    sessions_[*connection.session_].connection_.reset();
    connection.session_.reset();
  }
  // Issue a queued send of this fd before the fd closes, so that a reply sent
  // just before Close, such as a LogonReject, reaches the client. Then cancel
  // what is in flight; the fd may close now, because each operation holds its
  // own reference to the socket.
  io_uring *const ring = sockets_.ring_.Get();
  if (io_uring_sq_ready(ring) > 0)
  {
    static_cast<void>(io_uring_submit(ring));
  }
  if (connection.recv_in_flight_)
  {
    SubmitCancel(UserData(Op::Recv, connection.generation_, p_index), 0);
  }
  if (connection.send_in_flight_)
  {
    SubmitCancel(UserData(Op::Send, connection.generation_, p_index), 0);
  }
  connection.fd_.Reset();
  connection.read_size_ = 0;
  connection.send_begin_ = 0;
  connection.send_end_ = 0;
  ReleaseIfIdle(p_index);
}

void Gateway::ReleaseIfIdle(std::uint32_t p_index)
{
  const Connection &connection = connections_[p_index];
  if (!connection.recv_in_flight_ && !connection.send_in_flight_)
  {
    free_connections_.push_back(p_index);
  }
}

void Gateway::StartUring()
{
  // The calling thread becomes the only thread that may submit. It fails only
  // if the ring was not created disabled.
  [[maybe_unused]] const int enabled = io_uring_enable_rings(sockets_.ring_.Get());
  contract_assert(enabled == 0);
  ArmAccept();
}

void Gateway::PollUring()
{
  io_uring *const ring = sockets_.ring_.Get();
  if (io_uring_sq_ready(ring) > 0)
  {
    static_cast<void>(io_uring_submit_and_get_events(ring));
  }
  else if (io_uring_cq_ready(ring) == 0)
  {
    io_uring_cqe *cqe = nullptr;
    if (io_uring_peek_cqe(ring, &cqe) != 0)
    {
      return;
    }
  }
  // At most one CQ's worth per pass. Copy and advance before dispatch so
  // handlers that submit cannot overflow the CQ.
  std::uint32_t remaining = uring_cq_entries_;
  while (remaining > 0)
  {
    std::array<io_uring_cqe *, kCqeBatch> raw{};
    const unsigned limit = std::min(remaining, kCqeBatch);
    const unsigned count = io_uring_peek_batch_cqe(ring, raw.data(), limit);
    if (count == 0)
    {
      break;
    }
    std::array<Completion, kCqeBatch> batch{};
    for (unsigned index = 0; index < count; ++index)
    {
      batch[index] = {io_uring_cqe_get_data64(raw[index]), raw[index]->res, raw[index]->flags};
    }
    io_uring_cq_advance(ring, count);
    for (unsigned index = 0; index < count; ++index)
    {
      OnCompletion(batch[index].user_data_, batch[index].result_, batch[index].flags_);
    }
    remaining -= count;
  }
}

void Gateway::StopUring()
{
  // Cancel every operation, then wait until the kernel has returned every
  // buffer. Completions are only counted; no protocol work runs.
  SubmitCancel(0, IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL);
  io_uring *const ring = sockets_.ring_.Get();
  for (std::uint32_t wait = 0; uring_ops_ > 0 && wait < kStopWaits; ++wait)
  {
    io_uring_cqe *cqe = nullptr;
    __kernel_timespec timeout{.tv_sec = 0, .tv_nsec = kStopWaitNanoseconds};
    static_cast<void>(io_uring_submit_and_wait_timeout(ring, &cqe, 1, &timeout, nullptr));
    while (io_uring_peek_cqe(ring, &cqe) == 0)
    {
      // A successful accept transfers a descriptor even after shutdown starts.
      if (OpOf(io_uring_cqe_get_data64(cqe)) == Op::Accept && cqe->res >= 0)
      {
        ::close(cqe->res);
      }
      if (IsFinal(io_uring_cqe_get_data64(cqe), cqe->flags))
      {
        --uring_ops_;
      }
      io_uring_cqe_seen(ring, cqe);
    }
  }
}

void Gateway::OnCompletion(std::uint64_t p_user_data, std::int32_t p_result, std::uint32_t p_flags)
{
  if (IsFinal(p_user_data, p_flags))
  {
    --uring_ops_;
  }
  const Op op = OpOf(p_user_data);
  if (op == Op::Accept)
  {
    OnAccepted(p_result, p_flags);
    return;
  }
  if (op == Op::Cancel)
  {
    return; // the cancelled operation posts its own completion
  }
  const std::uint32_t index = IndexOf(p_user_data);
  const Connection &connection = connections_[index];
  // A slot is reused only after all its operations complete, so a completion
  // from an older generation is not expected; it is ignored all the same.
  if (GenerationOf(p_user_data) != connection.generation_)
  {
    return;
  }
  if (op == Op::Recv)
  {
    OnReceived(index, p_result);
  }
  else
  {
    OnSent(index, p_result);
  }
}

void Gateway::OnAccepted(std::int32_t p_result, std::uint32_t p_flags)
{
  if ((p_flags & IORING_CQE_F_MORE) == 0)
  {
    ArmAccept(); // the multishot accept has ended, for example on an error
  }
  if (p_result >= 0)
  {
    Adopt(UniqueFd{p_result});
  }
}

void Gateway::OnReceived(std::uint32_t p_index, std::int32_t p_result)
{
  Connection &connection = connections_[p_index];
  if (!connection.recv_in_flight_)
  {
    return;
  }
  connection.recv_in_flight_ = false;
  if (!connection.fd_.IsOpen())
  {
    ReleaseIfIdle(p_index);
    return;
  }
  if (IsRetry(p_result))
  {
    ArmRecv(p_index);
    return;
  }
  if (p_result <= 0)
  {
    Close(p_index);
    return;
  }
  connection.read_size_ += static_cast<std::size_t>(p_result);
  ProcessFrames(p_index);
  if (connection.fd_.IsOpen())
  {
    ArmRecv(p_index);
  }
}

void Gateway::OnSent(std::uint32_t p_index, std::int32_t p_result)
{
  Connection &connection = connections_[p_index];
  if (!connection.send_in_flight_)
  {
    return;
  }
  connection.send_in_flight_ = false;
  if (!connection.fd_.IsOpen())
  {
    ReleaseIfIdle(p_index);
    return;
  }
  if (p_result <= 0 && !IsRetry(p_result))
  {
    Close(p_index);
    return;
  }
  if (p_result > 0)
  {
    connection.send_begin_ += static_cast<std::size_t>(p_result);
  }
  // No send is in flight now, so the sent bytes can go. The rest, with what was
  // appended meanwhile, is sent at the end of this iteration; until then
  // Append may write and compact as well.
  Compact(p_index);
  if (connection.send_end_ > 0)
  {
    MarkPendingFlush(p_index);
  }
}

void Gateway::ArmAccept()
{
  if (stop_.load(std::memory_order_relaxed))
  {
    return;
  }
  io_uring_sqe *const sqe = GetSqe(sockets_.ring_.Get());
  io_uring_prep_multishot_accept(sqe, sockets_.listener_.Get(), nullptr, nullptr,
                                 SOCK_NONBLOCK | SOCK_CLOEXEC);
  io_uring_sqe_set_data64(sqe, UserData(Op::Accept, 0, 0));
  ++uring_ops_;
}

void Gateway::ArmRecv(std::uint32_t p_index)
{
  Connection &connection = connections_[p_index];
  // Compaction leaves less than one frame, and the buffer holds several.
  contract_assert(connection.read_size_ < kReadBufferSize);
  contract_assert(!connection.recv_in_flight_);
  const std::span<std::byte> space = ReadBuffer(p_index).subspan(connection.read_size_);
  io_uring_sqe *const sqe = GetSqe(sockets_.ring_.Get());
  io_uring_prep_recv(sqe, connection.fd_.Get(), space.data(), space.size(), 0);
  io_uring_sqe_set_data64(sqe, UserData(Op::Recv, connection.generation_, p_index));
  connection.recv_in_flight_ = true;
  ++uring_ops_;
}

void Gateway::SubmitSend(std::uint32_t p_index)
{
  Connection &connection = connections_[p_index];
  if (connection.send_in_flight_ || connection.send_begin_ == connection.send_end_)
  {
    return;
  }
  const std::span<const std::byte> unsent = SendBuffer(p_index).subspan(
      connection.send_begin_, connection.send_end_ - connection.send_begin_);
  io_uring_sqe *const sqe = GetSqe(sockets_.ring_.Get());
  io_uring_prep_send(sqe, connection.fd_.Get(), unsent.data(), unsent.size(), MSG_NOSIGNAL);
  io_uring_sqe_set_data64(sqe, UserData(Op::Send, connection.generation_, p_index));
  connection.send_in_flight_ = true;
  ++uring_ops_;
}

void Gateway::SubmitCancel(std::uint64_t p_user_data, int p_flags)
{
  io_uring_sqe *const sqe = GetSqe(sockets_.ring_.Get());
  io_uring_prep_cancel64(sqe, p_user_data, p_flags);
  io_uring_sqe_set_data64(sqe, UserData(Op::Cancel, 0, 0));
}

} // namespace mex
