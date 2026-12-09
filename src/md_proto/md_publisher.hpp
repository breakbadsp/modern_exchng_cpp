#pragma once

#include "gateway.hpp"
#include "md_exec.hpp"
#include "md_ring.hpp"
#include "md_wire.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace mex::md_proto
{

constexpr std::size_t kSymbolsMax = 64;
constexpr std::size_t kSubscribersLimit = 256;

struct PublisherConfig
{
  std::string listen_address_{"127.0.0.1"};
  std::uint16_t port_ = 0;
  std::vector<std::uint32_t> symbol_ids_{};
  std::chrono::nanoseconds publish_interval_{std::chrono::milliseconds{1}};
  std::chrono::milliseconds heartbeat_interval_{std::chrono::seconds{1}};
  std::chrono::milliseconds stall_timeout_{std::chrono::seconds{5}};
  std::size_t ring_slots_ = 4096;
  std::size_t subscribers_max_ = 64;
};

struct PublisherStats
{
  std::uint64_t frames_published_ = 0;
  std::uint64_t bytes_sent_ = 0;
  std::uint64_t subscribers_accepted_ = 0;
  std::uint64_t slow_evictions_ = 0;
};

// First-principles, zero-allocation steady-state Market Data Publisher.
// - Producer threads publish into lock-free triple-buffered BookChannels.
// - Publisher thread runs a single-threaded IoUringScheduler (mini std::execution).
// - Binary frames are encoded once into BroadcastRing and fanned out with zero
//   per-subscriber copies or std::shared_ptr refcounts.
class FastMarketDataPublisher final
{
  struct PassKey
  {
  };

public:
  [[nodiscard]] static std::expected<std::unique_ptr<FastMarketDataPublisher>, std::string>
  Create(const PublisherConfig &p_config);

  FastMarketDataPublisher(PassKey, PublisherConfig p_config, TcpListener p_listener,
                          IoUringScheduler p_sched);

  FastMarketDataPublisher(const FastMarketDataPublisher &) = delete;
  FastMarketDataPublisher &operator=(const FastMarketDataPublisher &) = delete;
  FastMarketDataPublisher(FastMarketDataPublisher &&) = delete;
  FastMarketDataPublisher &operator=(FastMarketDataPublisher &&) = delete;

  [[nodiscard]] std::uint16_t Port() const noexcept { return listener_.port_; }
  [[nodiscard]] std::size_t SymbolCount() const noexcept { return symbol_count_; }

  // clang-format off
  [[nodiscard]] BookChannel &Channel(std::size_t p_symbol_index) noexcept
    pre(p_symbol_index < symbol_count_)
  // clang-format on
  {
    return symbols_[p_symbol_index].channel_;
  }

  // Starts the publisher thread. Keep this object alive until the jthread joins.
  [[nodiscard]] std::jthread Start() &;

  [[nodiscard]] PublisherStats Stats() const noexcept;

private:
  using Clock = std::chrono::steady_clock;

  struct SymbolSlot
  {
    std::uint32_t symbol_id_ = 0;
    BookChannel channel_{};
    DepthSnapshot last_depth_{};
    std::uint64_t sequence_ = 0;
  };

  struct AcceptReceiver
  {
    FastMarketDataPublisher *pub_ = nullptr;
    void SetValue(UniqueFd p_fd) noexcept;
    void SetError(int p_errno) noexcept;
    void SetStopped() noexcept;
  };

  struct TickReceiver
  {
    FastMarketDataPublisher *pub_ = nullptr;
    void SetValue() noexcept;
    void SetError(int p_errno) noexcept;
    void SetStopped() noexcept;
  };

  struct SendReceiver
  {
    FastMarketDataPublisher *pub_ = nullptr;
    std::size_t slot_index_ = 0;
    void SetValue(std::size_t p_bytes) noexcept;
    void SetError(int p_errno) noexcept;
    void SetStopped() noexcept;
  };

  struct SubscriberSlot
  {
    UniqueFd socket_{};
    std::unique_ptr<std::byte[]> snapshot_buf_{};
    std::size_t snapshot_len_ = 0;
    std::size_t snapshot_sent_ = 0;
    std::uint64_t read_seq_ = 0;
    std::uint32_t frame_offset_ = 0;
    Clock::time_point last_progress_{};
    bool active_ = false;
    bool closing_ = false;
    std::optional<SendOp<SendReceiver>> send_op_{};
  };

  void Run(std::stop_token p_stop) noexcept;
  void ArmAccept() noexcept;
  void ArmTick() noexcept;
  void OnAccept(UniqueFd p_fd) noexcept;
  void OnTick() noexcept;
  void OnSendValue(std::size_t p_slot_index, std::size_t p_bytes) noexcept;
  void OnSendClosed(std::size_t p_slot_index) noexcept;
  void EvictSubscriber(std::size_t p_slot_index, bool p_slow) noexcept;
  void DriveSubscriber(std::size_t p_slot_index, Clock::time_point p_now) noexcept;
  void EncodeAllSnapshots(SubscriberSlot &p_slot) const noexcept;
  void CollectDeltas(Clock::time_point p_now) noexcept;
  void Shutdown() noexcept;

  PublisherConfig config_;
  TcpListener listener_;
  IoUringScheduler sched_;
  BroadcastRing ring_;
  std::unique_ptr<SymbolSlot[]> symbols_{};
  std::size_t symbol_count_ = 0;
  std::unique_ptr<SubscriberSlot[]> subscribers_{};
  std::size_t subscribers_max_ = 0;
  std::size_t snapshot_buf_capacity_ = 0;
  std::uint64_t heartbeat_seq_ = 0;
  Clock::time_point next_heartbeat_{};
  bool stopping_ = false;

  std::optional<AcceptOp<AcceptReceiver>> accept_op_{};
  std::optional<TimeoutOp<TickReceiver>> tick_op_{};

  std::atomic<std::uint64_t> frames_published_{0};
  std::atomic<std::uint64_t> bytes_sent_{0};
  std::atomic<std::uint64_t> subscribers_accepted_{0};
  std::atomic<std::uint64_t> slow_evictions_{0};
};

} // namespace mex::md_proto
