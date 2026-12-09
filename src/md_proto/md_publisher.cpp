#include "md_publisher.hpp"

#include <bit>
#include <cerrno>
#include <format>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <system_error>

namespace mex::md_proto
{
namespace
{

constexpr std::uint32_t kSqEntriesMin = 64;
constexpr std::size_t kShutdownPollsMax = 200;
constexpr auto kPollSlice = std::chrono::milliseconds{5};

[[nodiscard]] std::expected<void, std::string> ValidateConfig(const PublisherConfig &p_config)
{
  if (p_config.symbol_ids_.empty() || p_config.symbol_ids_.size() > kSymbolsMax)
  {
    return std::unexpected(std::format("symbol count {} must be in [1, {}]",
                                       p_config.symbol_ids_.size(), kSymbolsMax));
  }
  if (p_config.subscribers_max_ == 0 || p_config.subscribers_max_ > kSubscribersLimit)
  {
    return std::unexpected(std::format("subscribers_max {} must be in [1, {}]",
                                       p_config.subscribers_max_, kSubscribersLimit));
  }
  if (p_config.ring_slots_ < 256 || !std::has_single_bit(p_config.ring_slots_))
  {
    return std::unexpected("ring_slots must be a power of two >= 256");
  }
  if (p_config.publish_interval_.count() <= 0)
  {
    return std::unexpected("publish_interval must be positive");
  }
  return {};
}

void ConfigureClientSocket(int p_fd) noexcept
{
  const int one = 1;
  static_cast<void>(::setsockopt(p_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)));
}

} // namespace

void FastMarketDataPublisher::AcceptReceiver::SetValue(UniqueFd p_fd) noexcept
{
  pub_->OnAccept(std::move(p_fd));
}

void FastMarketDataPublisher::AcceptReceiver::SetError(int /*p_errno*/) noexcept
{
  if (!pub_->stopping_)
  {
    pub_->ArmAccept();
  }
}

void FastMarketDataPublisher::AcceptReceiver::SetStopped() noexcept {}

void FastMarketDataPublisher::TickReceiver::SetValue() noexcept { pub_->OnTick(); }

void FastMarketDataPublisher::TickReceiver::SetError(int /*p_errno*/) noexcept
{
  if (!pub_->stopping_)
  {
    pub_->ArmTick();
  }
}

void FastMarketDataPublisher::TickReceiver::SetStopped() noexcept {}

void FastMarketDataPublisher::SendReceiver::SetValue(std::size_t p_bytes) noexcept
{
  pub_->OnSendValue(slot_index_, p_bytes);
}

void FastMarketDataPublisher::SendReceiver::SetError(int p_errno) noexcept
{
  if (p_errno == EAGAIN || p_errno == EINTR)
  {
    if (!pub_->stopping_ && !pub_->subscribers_[slot_index_].closing_)
    {
      pub_->DriveSubscriber(slot_index_, Clock::now());
      return;
    }
  }
  pub_->OnSendClosed(slot_index_);
}

void FastMarketDataPublisher::SendReceiver::SetStopped() noexcept
{
  pub_->OnSendClosed(slot_index_);
}

std::expected<std::unique_ptr<FastMarketDataPublisher>, std::string>
FastMarketDataPublisher::Create(const PublisherConfig &p_config)
{
  if (const auto valid = ValidateConfig(p_config); !valid.has_value())
  {
    return std::unexpected(valid.error());
  }
  auto listener = OpenTcpListener(p_config.listen_address_, p_config.port_);
  if (!listener.has_value())
  {
    return std::unexpected(std::move(listener.error()));
  }
  const std::uint32_t sq_entries =
      std::max(kSqEntriesMin, static_cast<std::uint32_t>(p_config.subscribers_max_ * 2 + 16));
  auto sched = IoUringScheduler::Create(sq_entries, sq_entries * 2);
  if (!sched.has_value())
  {
    return std::unexpected(
        std::format("io_uring setup: {}", std::system_category().message(sched.error())));
  }
  return std::make_unique<FastMarketDataPublisher>(PassKey{}, p_config, std::move(*listener),
                                                   std::move(*sched));
}

FastMarketDataPublisher::FastMarketDataPublisher(PassKey, PublisherConfig p_config,
                                                 TcpListener p_listener, IoUringScheduler p_sched)
    : config_{std::move(p_config)}, listener_{std::move(p_listener)}, sched_{std::move(p_sched)},
      ring_{config_.ring_slots_},
      symbols_{std::make_unique<SymbolSlot[]>(config_.symbol_ids_.size())},
      symbol_count_{config_.symbol_ids_.size()},
      subscribers_{std::make_unique<SubscriberSlot[]>(config_.subscribers_max_)},
      subscribers_max_{config_.subscribers_max_},
      snapshot_buf_capacity_{symbol_count_ * kFrameBytesMax}
{
  for (std::size_t index = 0; index < symbol_count_; ++index)
  {
    symbols_[index].symbol_id_ = config_.symbol_ids_[index];
  }
  // Preallocate every subscriber's snapshot staging buffer at startup so the
  // event loop performs zero heap allocations when clients connect.
  for (std::size_t index = 0; index < subscribers_max_; ++index)
  {
    subscribers_[index].snapshot_buf_ = std::make_unique<std::byte[]>(snapshot_buf_capacity_);
  }
}

std::jthread FastMarketDataPublisher::Start() &
{
  return std::jthread{[this](std::stop_token p_stop) { Run(p_stop); }};
}

PublisherStats FastMarketDataPublisher::Stats() const noexcept
{
  return PublisherStats{
      .frames_published_ = frames_published_.load(std::memory_order_relaxed),
      .bytes_sent_ = bytes_sent_.load(std::memory_order_relaxed),
      .subscribers_accepted_ = subscribers_accepted_.load(std::memory_order_relaxed),
      .slow_evictions_ = slow_evictions_.load(std::memory_order_relaxed),
  };
}

void FastMarketDataPublisher::Run(std::stop_token p_stop) noexcept
{
  if (!sched_.Enable().has_value())
  {
    return;
  }
  next_heartbeat_ = Clock::now() + config_.heartbeat_interval_;
  ArmAccept();
  ArmTick();

  while (!p_stop.stop_requested())
  {
    static_cast<void>(sched_.PollOnce(kPollSlice));
  }
  Shutdown();
}

void FastMarketDataPublisher::ArmAccept() noexcept
{
  const AcceptSender sender{.sched_ = &sched_, .listen_fd_ = listener_.fd_.Get()};
  accept_op_.emplace(
      EmplaceFrom{[&]() noexcept { return sender.Connect(AcceptReceiver{.pub_ = this}); }});
  accept_op_->Start();
}

void FastMarketDataPublisher::ArmTick() noexcept
{
  const TimeoutSender sender{.sched_ = &sched_, .delay_ = config_.publish_interval_};
  tick_op_.emplace(
      EmplaceFrom{[&]() noexcept { return sender.Connect(TickReceiver{.pub_ = this}); }});
  tick_op_->Start();
}

void FastMarketDataPublisher::OnAccept(UniqueFd p_fd) noexcept
{
  if (stopping_)
  {
    return;
  }
  std::size_t free_slot = subscribers_max_;
  for (std::size_t index = 0; index < subscribers_max_; ++index)
  {
    if (!subscribers_[index].active_ && !subscribers_[index].closing_)
    {
      free_slot = index;
      break;
    }
  }
  if (free_slot < subscribers_max_)
  {
    ConfigureClientSocket(p_fd.Get());
    SubscriberSlot &slot = subscribers_[free_slot];
    slot.socket_ = std::move(p_fd);
    slot.snapshot_sent_ = 0;
    slot.read_seq_ = ring_.WriteSeq();
    slot.frame_offset_ = 0;
    slot.last_progress_ = Clock::now();
    slot.active_ = true;
    slot.closing_ = false;
    EncodeAllSnapshots(slot);
    subscribers_accepted_.fetch_add(1, std::memory_order_relaxed);
    DriveSubscriber(free_slot, slot.last_progress_);
  }
  ArmAccept();
}

void FastMarketDataPublisher::EncodeAllSnapshots(SubscriberSlot &p_slot) const noexcept
{
  std::size_t offset = 0;
  for (std::size_t index = 0; index < symbol_count_; ++index)
  {
    const SymbolSlot &sym = symbols_[index];
    const std::span<std::byte> dst{p_slot.snapshot_buf_.get() + offset, kFrameBytesMax};
    offset += EncodeSnapshot(sym.symbol_id_, sym.sequence_, sym.last_depth_, dst);
  }
  p_slot.snapshot_len_ = offset;
}

void FastMarketDataPublisher::CollectDeltas(Clock::time_point p_now) noexcept
{
  DepthSnapshot current{};
  for (std::size_t index = 0; index < symbol_count_; ++index)
  {
    SymbolSlot &sym = symbols_[index];
    if (!sym.channel_.TryTake(current))
    {
      continue;
    }
    const std::span<std::byte> out = ring_.AcquireWriteBuffer();
    const std::size_t bytes =
        EncodeDelta(sym.symbol_id_, sym.sequence_ + 1, current, sym.last_depth_, out);
    if (bytes > 0)
    {
      ++sym.sequence_;
      sym.last_depth_ = current;
      ring_.Commit(bytes);
      frames_published_.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (p_now >= next_heartbeat_)
  {
    const std::span<std::byte> out = ring_.AcquireWriteBuffer();
    const std::size_t bytes = EncodeHeartbeat(++heartbeat_seq_, out);
    ring_.Commit(bytes);
    frames_published_.fetch_add(1, std::memory_order_relaxed);
    next_heartbeat_ = p_now + config_.heartbeat_interval_;
  }
}

void FastMarketDataPublisher::OnTick() noexcept
{
  if (stopping_)
  {
    return;
  }
  const auto now = Clock::now();
  CollectDeltas(now);

  for (std::size_t index = 0; index < subscribers_max_; ++index)
  {
    SubscriberSlot &slot = subscribers_[index];
    if (!slot.active_ || slot.closing_)
    {
      continue;
    }
    const bool has_pending =
        slot.snapshot_sent_ < slot.snapshot_len_ || slot.read_seq_ < ring_.WriteSeq();
    if (ring_.IsOverrun(slot.read_seq_) ||
        (has_pending && now - slot.last_progress_ >= config_.stall_timeout_))
    {
      EvictSubscriber(index, true);
      continue;
    }
    if (has_pending && (!slot.send_op_.has_value() || !slot.send_op_->active_))
    {
      DriveSubscriber(index, now);
    }
  }
  ArmTick();
}

void FastMarketDataPublisher::DriveSubscriber(std::size_t p_slot_index,
                                              Clock::time_point p_now) noexcept
{
  SubscriberSlot &slot = subscribers_[p_slot_index];
  if (!slot.active_ || slot.closing_ || stopping_)
  {
    return;
  }
  std::span<const std::byte> chunk{};
  if (slot.snapshot_sent_ < slot.snapshot_len_)
  {
    chunk = std::span<const std::byte>{slot.snapshot_buf_.get() + slot.snapshot_sent_,
                                       slot.snapshot_len_ - slot.snapshot_sent_};
  }
  else if (slot.read_seq_ < ring_.WriteSeq())
  {
    if (ring_.IsOverrun(slot.read_seq_))
    {
      EvictSubscriber(p_slot_index, true);
      return;
    }
    const auto frame = ring_.Read(slot.read_seq_);
    chunk = frame.subspan(slot.frame_offset_);
  }
  else
  {
    return;
  }
  if (!slot.send_op_.has_value() || !slot.send_op_->active_)
  {
    slot.last_progress_ = p_now;
  }
  const SendSender sender{.sched_ = &sched_, .fd_ = slot.socket_.Get(), .bytes_ = chunk};
  slot.send_op_.emplace(EmplaceFrom{
      [&]() noexcept
      { return sender.Connect(SendReceiver{.pub_ = this, .slot_index_ = p_slot_index}); }});
  slot.send_op_->Start();
}

void FastMarketDataPublisher::OnSendValue(std::size_t p_slot_index, std::size_t p_bytes) noexcept
{
  SubscriberSlot &slot = subscribers_[p_slot_index];
  if (slot.closing_ || stopping_ || p_bytes == 0)
  {
    OnSendClosed(p_slot_index);
    return;
  }
  bytes_sent_.fetch_add(p_bytes, std::memory_order_relaxed);
  const auto now = Clock::now();
  slot.last_progress_ = now;
  if (slot.snapshot_sent_ < slot.snapshot_len_)
  {
    slot.snapshot_sent_ += p_bytes;
  }
  else
  {
    if (ring_.IsOverrun(slot.read_seq_))
    {
      EvictSubscriber(p_slot_index, true);
      return;
    }
    const auto frame = ring_.Read(slot.read_seq_);
    slot.frame_offset_ += static_cast<std::uint32_t>(p_bytes);
    if (slot.frame_offset_ >= frame.size())
    {
      ++slot.read_seq_;
      slot.frame_offset_ = 0;
    }
  }
  DriveSubscriber(p_slot_index, now);
}

void FastMarketDataPublisher::OnSendClosed(std::size_t p_slot_index) noexcept
{
  SubscriberSlot &slot = subscribers_[p_slot_index];
  slot.socket_.Reset();
  slot.active_ = false;
  slot.closing_ = false;
}

void FastMarketDataPublisher::EvictSubscriber(std::size_t p_slot_index, bool p_slow) noexcept
{
  SubscriberSlot &slot = subscribers_[p_slot_index];
  if (p_slow)
  {
    slow_evictions_.fetch_add(1, std::memory_order_relaxed);
  }
  if (slot.send_op_.has_value() && slot.send_op_->active_)
  {
    slot.closing_ = true;
    slot.send_op_->RequestCancel();
    return;
  }
  OnSendClosed(p_slot_index);
}

void FastMarketDataPublisher::Shutdown() noexcept
{
  stopping_ = true;
  if (accept_op_.has_value() && accept_op_->active_)
  {
    accept_op_->RequestCancel();
  }
  if (tick_op_.has_value() && tick_op_->active_)
  {
    tick_op_->RequestCancel();
  }
  for (std::size_t index = 0; index < subscribers_max_; ++index)
  {
    if (subscribers_[index].active_)
    {
      EvictSubscriber(index, false);
    }
  }
  for (std::size_t poll = 0; poll < kShutdownPollsMax && sched_.InFlightCount() > 0; ++poll)
  {
    static_cast<void>(sched_.PollOnce(kPollSlice));
  }
}

} // namespace mex::md_proto
