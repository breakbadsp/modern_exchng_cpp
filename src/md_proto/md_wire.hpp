#pragma once

#include "types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <type_traits>

namespace mex::md_proto
{

// Fixed binary wire protocol for market data (little-endian host layout).
// Designed for zero-allocation encoding/decoding and direct DMA/socket sends.
constexpr std::uint32_t kWireMagic = 0x4D455844U; // "MEXD"
constexpr std::uint16_t kWireVersion = 1;
constexpr std::size_t kDepthLevelsMax = 20;

enum class FrameType : std::uint8_t
{
  Snapshot = 0,
  Delta,
  Heartbeat,
};

enum class DecodeError : std::uint8_t
{
  ShortBuffer = 0,
  BadMagic,
  BadVersion,
  BadFrameType,
  TooManyLevels,
  PayloadMismatch,
};

struct FrameHeader
{
  std::uint32_t magic_ = kWireMagic;
  std::uint16_t version_ = kWireVersion;
  std::uint8_t frame_type_ = 0;
  std::uint8_t bid_count_ = 0;
  std::uint8_t ask_count_ = 0;
  std::uint8_t reserved_0_ = 0;
  std::uint16_t payload_bytes_ = 0;
  std::uint32_t symbol_id_ = 0;
  std::uint64_t sequence_ = 0;
};

struct WireLevel
{
  std::int64_t price_ticks_ = 0;
  std::uint64_t quantity_ = 0;

  bool operator==(const WireLevel &) const = default;
};

static_assert(std::is_trivially_copyable_v<FrameHeader>);
static_assert(sizeof(FrameHeader) == 24);
static_assert(std::is_trivially_copyable_v<WireLevel>);
static_assert(sizeof(WireLevel) == 16);

// A delta can remove kDepthLevelsMax old levels and add kDepthLevelsMax new
// levels on each side: 4 * kDepthLevelsMax levels total.
constexpr std::size_t kDeltaLevelsPerSideMax = 2 * kDepthLevelsMax;
constexpr std::size_t kFrameBytesMax =
    sizeof(FrameHeader) + (2 * kDeltaLevelsPerSideMax * sizeof(WireLevel));

// Fixed-size depth snapshot for one symbol. Contiguous and trivially copyable
// so triple-buffer handoffs copy a single cache-friendly struct.
struct DepthSnapshot
{
  std::array<WireLevel, kDepthLevelsMax> bids_{};
  std::array<WireLevel, kDepthLevelsMax> asks_{};
  std::uint8_t bid_count_ = 0;
  std::uint8_t ask_count_ = 0;
};

static_assert(std::is_trivially_copyable_v<DepthSnapshot>);

struct DecodedFrame
{
  FrameType type_ = FrameType::Snapshot;
  std::uint32_t symbol_id_ = 0;
  std::uint64_t sequence_ = 0;
  std::uint8_t bid_count_ = 0;
  std::uint8_t ask_count_ = 0;
  std::uint16_t frame_bytes_ = 0;
};

// Pure side-diff helper: appends changed/removed levels (quantity 0 = removed)
// into p_out and returns the number of levels written.
// clang-format off
[[nodiscard]] inline std::uint8_t DiffSide(std::span<const WireLevel> p_now,
                                           std::span<const WireLevel> p_before,
                                           Side p_side,
                                           std::span<WireLevel> p_out)
  pre(p_now.size() <= kDepthLevelsMax)
  pre(p_before.size() <= kDepthLevelsMax)
  pre(p_out.size() >= kDeltaLevelsPerSideMax)
// clang-format on
{
  std::size_t now = 0;
  std::size_t before = 0;
  std::uint8_t written = 0;
  const auto better = [p_side](std::int64_t p_lhs, std::int64_t p_rhs) noexcept
  { return p_side == Side::Buy ? p_lhs > p_rhs : p_lhs < p_rhs; };

  while (now < p_now.size() || before < p_before.size())
  {
    if (before == p_before.size() ||
        (now < p_now.size() && better(p_now[now].price_ticks_, p_before[before].price_ticks_)))
    {
      p_out[written++] = p_now[now++];
    }
    else if (now == p_now.size() || better(p_before[before].price_ticks_, p_now[now].price_ticks_))
    {
      p_out[written++] = WireLevel{p_before[before++].price_ticks_, 0};
    }
    else
    {
      if (p_now[now].quantity_ != p_before[before].quantity_)
      {
        p_out[written++] = p_now[now];
      }
      ++now;
      ++before;
    }
  }
  return written;
}

// clang-format off
[[nodiscard]] inline std::size_t EncodeSnapshot(std::uint32_t p_symbol_id,
                                                std::uint64_t p_sequence,
                                                const DepthSnapshot &p_depth,
                                                std::span<std::byte> p_out)
  pre(p_depth.bid_count_ <= kDepthLevelsMax)
  pre(p_depth.ask_count_ <= kDepthLevelsMax)
  pre(p_out.size() >= kFrameBytesMax)
// clang-format on
{
  const std::size_t level_count =
      static_cast<std::size_t>(p_depth.bid_count_) + static_cast<std::size_t>(p_depth.ask_count_);
  const std::size_t payload_bytes = level_count * sizeof(WireLevel);
  const FrameHeader header{
      .magic_ = kWireMagic,
      .version_ = kWireVersion,
      .frame_type_ = static_cast<std::uint8_t>(FrameType::Snapshot),
      .bid_count_ = p_depth.bid_count_,
      .ask_count_ = p_depth.ask_count_,
      .reserved_0_ = 0,
      .payload_bytes_ = static_cast<std::uint16_t>(payload_bytes),
      .symbol_id_ = p_symbol_id,
      .sequence_ = p_sequence,
  };
  std::memcpy(p_out.data(), &header, sizeof(header));
  std::size_t offset = sizeof(header);
  if (p_depth.bid_count_ > 0)
  {
    const std::size_t bytes = static_cast<std::size_t>(p_depth.bid_count_) * sizeof(WireLevel);
    std::memcpy(p_out.data() + offset, p_depth.bids_.data(), bytes);
    offset += bytes;
  }
  if (p_depth.ask_count_ > 0)
  {
    const std::size_t bytes = static_cast<std::size_t>(p_depth.ask_count_) * sizeof(WireLevel);
    std::memcpy(p_out.data() + offset, p_depth.asks_.data(), bytes);
    offset += bytes;
  }
  return offset;
}

// Returns 0 if p_now and p_before are identical (caller does not advance seq).
// clang-format off
[[nodiscard]] inline std::size_t EncodeDelta(std::uint32_t p_symbol_id,
                                             std::uint64_t p_sequence,
                                             const DepthSnapshot &p_now,
                                             const DepthSnapshot &p_before,
                                             std::span<std::byte> p_out)
  pre(p_now.bid_count_ <= kDepthLevelsMax)
  pre(p_now.ask_count_ <= kDepthLevelsMax)
  pre(p_before.bid_count_ <= kDepthLevelsMax)
  pre(p_before.ask_count_ <= kDepthLevelsMax)
  pre(p_out.size() >= kFrameBytesMax)
// clang-format on
{
  std::array<WireLevel, kDeltaLevelsPerSideMax> bid_diff{};
  std::array<WireLevel, kDeltaLevelsPerSideMax> ask_diff{};
  const std::uint8_t bid_count =
      DiffSide(std::span{p_now.bids_}.first(p_now.bid_count_),
               std::span{p_before.bids_}.first(p_before.bid_count_), Side::Buy, bid_diff);
  const std::uint8_t ask_count =
      DiffSide(std::span{p_now.asks_}.first(p_now.ask_count_),
               std::span{p_before.asks_}.first(p_before.ask_count_), Side::Sell, ask_diff);
  if (bid_count == 0 && ask_count == 0)
  {
    return 0;
  }
  const std::size_t payload_bytes =
      (static_cast<std::size_t>(bid_count) + static_cast<std::size_t>(ask_count)) *
      sizeof(WireLevel);
  const FrameHeader header{
      .magic_ = kWireMagic,
      .version_ = kWireVersion,
      .frame_type_ = static_cast<std::uint8_t>(FrameType::Delta),
      .bid_count_ = bid_count,
      .ask_count_ = ask_count,
      .reserved_0_ = 0,
      .payload_bytes_ = static_cast<std::uint16_t>(payload_bytes),
      .symbol_id_ = p_symbol_id,
      .sequence_ = p_sequence,
  };
  std::memcpy(p_out.data(), &header, sizeof(header));
  std::size_t offset = sizeof(header);
  if (bid_count > 0)
  {
    const std::size_t bytes = static_cast<std::size_t>(bid_count) * sizeof(WireLevel);
    std::memcpy(p_out.data() + offset, bid_diff.data(), bytes);
    offset += bytes;
  }
  if (ask_count > 0)
  {
    const std::size_t bytes = static_cast<std::size_t>(ask_count) * sizeof(WireLevel);
    std::memcpy(p_out.data() + offset, ask_diff.data(), bytes);
    offset += bytes;
  }
  return offset;
}

// clang-format off
[[nodiscard]] inline std::size_t EncodeHeartbeat(std::uint64_t p_sequence,
                                                 std::span<std::byte> p_out)
  pre(p_out.size() >= sizeof(FrameHeader))
// clang-format on
{
  const FrameHeader header{
      .magic_ = kWireMagic,
      .version_ = kWireVersion,
      .frame_type_ = static_cast<std::uint8_t>(FrameType::Heartbeat),
      .bid_count_ = 0,
      .ask_count_ = 0,
      .reserved_0_ = 0,
      .payload_bytes_ = 0,
      .symbol_id_ = 0,
      .sequence_ = p_sequence,
  };
  std::memcpy(p_out.data(), &header, sizeof(header));
  return sizeof(header);
}

[[nodiscard]] inline std::expected<DecodedFrame, DecodeError>
DecodeHeader(std::span<const std::byte> p_bytes) noexcept
{
  if (p_bytes.size() < sizeof(FrameHeader))
  {
    return std::unexpected(DecodeError::ShortBuffer);
  }
  FrameHeader header{};
  std::memcpy(&header, p_bytes.data(), sizeof(header));
  if (header.magic_ != kWireMagic)
  {
    return std::unexpected(DecodeError::BadMagic);
  }
  if (header.version_ != kWireVersion)
  {
    return std::unexpected(DecodeError::BadVersion);
  }
  if (header.frame_type_ > static_cast<std::uint8_t>(FrameType::Heartbeat))
  {
    return std::unexpected(DecodeError::BadFrameType);
  }
  const auto type = static_cast<FrameType>(header.frame_type_);
  const std::size_t max_side = type == FrameType::Delta ? kDeltaLevelsPerSideMax : kDepthLevelsMax;
  if (header.bid_count_ > max_side || header.ask_count_ > max_side)
  {
    return std::unexpected(DecodeError::TooManyLevels);
  }
  const std::size_t expected_payload =
      (static_cast<std::size_t>(header.bid_count_) + static_cast<std::size_t>(header.ask_count_)) *
      sizeof(WireLevel);
  if (header.payload_bytes_ != expected_payload)
  {
    return std::unexpected(DecodeError::PayloadMismatch);
  }
  const std::size_t total_bytes = sizeof(FrameHeader) + expected_payload;
  if (p_bytes.size() < total_bytes)
  {
    return std::unexpected(DecodeError::ShortBuffer);
  }
  return DecodedFrame{
      .type_ = type,
      .symbol_id_ = header.symbol_id_,
      .sequence_ = header.sequence_,
      .bid_count_ = header.bid_count_,
      .ask_count_ = header.ask_count_,
      .frame_bytes_ = static_cast<std::uint16_t>(total_bytes),
  };
}

} // namespace mex::md_proto
