#pragma once

#include "md_wire.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>

namespace mex::md_proto
{

// Lock-free triple buffer for one symbol (single writer, single reader).
// The matching thread writes into its private slot and atomically swaps it with
// the exchange slot. Zero locks, zero heap allocations, zero blocking.
class BookChannel final
{
public:
  void Publish(const DepthSnapshot &p_snapshot) noexcept
  {
    slots_[write_slot_] = p_snapshot;
    write_slot_ =
        exchange_slot_.exchange(write_slot_ | kReadyBit, std::memory_order_acq_rel) & ~kReadyBit;
  }

  // Returns true and writes the latest snapshot into p_out when new data arrived.
  [[nodiscard]] bool TryTake(DepthSnapshot &p_out) noexcept
  {
    if ((exchange_slot_.load(std::memory_order_relaxed) & kReadyBit) == 0)
    {
      return false;
    }
    read_slot_ = exchange_slot_.exchange(read_slot_, std::memory_order_acq_rel) & ~kReadyBit;
    p_out = slots_[read_slot_];
    return true;
  }

private:
  static constexpr unsigned kReadyBit = 4U;
  static_assert(std::atomic<unsigned>::is_always_lock_free);

  std::array<DepthSnapshot, 3> slots_{};
  alignas(64) unsigned write_slot_ = 0;
  alignas(64) unsigned read_slot_ = 1;
  alignas(64) std::atomic<unsigned> exchange_slot_{2};
};

// Fixed-capacity single-writer broadcast ring of pre-serialized binary frames.
// All subscribers share the same immutable slot bytes using only a 64-bit cursor
// (zero std::shared_ptr, zero refcount atomics, zero per-subscriber copies).
// A subscriber whose cursor falls behind by more than MaxLag() is evicted.
class BroadcastRing final
{
public:
  struct Slot
  {
    std::array<std::byte, kFrameBytesMax> bytes_{};
    std::uint16_t length_ = 0;
  };

  // clang-format off
  explicit BroadcastRing(std::size_t p_slot_count)
    pre(p_slot_count >= 256)
    pre(std::has_single_bit(p_slot_count))
      : slots_{std::make_unique<Slot[]>(p_slot_count)}, mask_{p_slot_count - 1}
  {
  }
  // clang-format on

  BroadcastRing(const BroadcastRing &) = delete;
  BroadcastRing &operator=(const BroadcastRing &) = delete;
  BroadcastRing(BroadcastRing &&) noexcept = default;
  BroadcastRing &operator=(BroadcastRing &&) noexcept = default;

  // Reserves the next writable slot buffer. Call Commit(bytes) once encoded.
  [[nodiscard]] std::span<std::byte> AcquireWriteBuffer() noexcept
  {
    return slots_[write_seq_ & mask_].bytes_;
  }

  // clang-format off
  void Commit(std::size_t p_bytes) noexcept
    pre(p_bytes > 0)
    pre(p_bytes <= kFrameBytesMax)
  // clang-format on
  {
    slots_[write_seq_ & mask_].length_ = static_cast<std::uint16_t>(p_bytes);
    ++write_seq_;
  }

  [[nodiscard]] std::uint64_t WriteSeq() const noexcept { return write_seq_; }
  [[nodiscard]] std::size_t Capacity() const noexcept { return mask_ + 1; }

  // Leave a safety margin so an in-flight io_uring send cannot be overwritten
  // while the kernel is still reading its buffer.
  [[nodiscard]] std::size_t MaxLag() const noexcept { return Capacity() - kSafetyMargin; }

  [[nodiscard]] bool IsOverrun(std::uint64_t p_read_seq) const noexcept
  {
    return write_seq_ - p_read_seq > MaxLag();
  }

  // clang-format off
  [[nodiscard]] std::span<const std::byte> Read(std::uint64_t p_read_seq) const noexcept
    pre(p_read_seq < write_seq_)
    pre(!IsOverrun(p_read_seq))
  // clang-format on
  {
    const Slot &slot = slots_[p_read_seq & mask_];
    return std::span<const std::byte>{slot.bytes_.data(), slot.length_};
  }

private:
  // Margin keeps active in-flight kernel reads safe while a slow subscriber
  // cancel drains across a tick burst.
  static constexpr std::size_t kSafetyMargin = 128;

  std::unique_ptr<Slot[]> slots_{};
  std::size_t mask_ = 0;
  std::uint64_t write_seq_ = 0;
};

} // namespace mex::md_proto
