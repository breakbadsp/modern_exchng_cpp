#include "md_proto/md_exec.hpp"
#include "md_proto/md_publisher.hpp"
#include "md_proto/md_ring.hpp"
#include "md_proto/md_wire.hpp"

#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <vector>

namespace mex::md_proto
{
namespace
{

[[nodiscard]] UniqueFd ConnectLoopback(std::uint16_t p_port)
{
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  EXPECT_GE(fd, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(p_port);
  EXPECT_EQ(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr), 1);
  EXPECT_EQ(::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)), 0);
  timeval tv{.tv_sec = 2, .tv_usec = 0};
  EXPECT_EQ(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)), 0);
  return UniqueFd{fd};
}

[[nodiscard]] bool ReadExact(int p_fd, std::span<std::byte> p_out)
{
  std::size_t got = 0;
  while (got < p_out.size())
  {
    const ssize_t n = ::recv(p_fd, p_out.data() + got, p_out.size() - got, 0);
    if (n <= 0)
    {
      return false;
    }
    got += static_cast<std::size_t>(n);
  }
  return true;
}

[[nodiscard]] std::optional<DecodedFrame> ReadOneFrame(int p_fd, std::span<std::byte> p_buf)
{
  if (!ReadExact(p_fd, p_buf.first(sizeof(FrameHeader))))
  {
    return std::nullopt;
  }
  FrameHeader hdr{};
  std::memcpy(&hdr, p_buf.data(), sizeof(hdr));
  if (sizeof(FrameHeader) + hdr.payload_bytes_ > p_buf.size())
  {
    return std::nullopt;
  }
  if (hdr.payload_bytes_ > 0 &&
      !ReadExact(p_fd, p_buf.subspan(sizeof(FrameHeader), hdr.payload_bytes_)))
  {
    return std::nullopt;
  }
  const auto decoded = DecodeHeader(p_buf.first(sizeof(FrameHeader) + hdr.payload_bytes_));
  if (!decoded.has_value())
  {
    return std::nullopt;
  }
  return *decoded;
}

TEST(MdWireTest, SnapshotDeltaAndHeartbeatRoundTrip)
{
  DepthSnapshot before{};
  before.bids_[0] = WireLevel{100, 10};
  before.bids_[1] = WireLevel{99, 20};
  before.bid_count_ = 2;
  before.asks_[0] = WireLevel{101, 5};
  before.ask_count_ = 1;

  std::array<std::byte, kFrameBytesMax> buf{};
  const std::size_t snap_len = EncodeSnapshot(7, 1, before, buf);
  const auto snap = DecodeHeader(std::span{buf}.first(snap_len));
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->type_, FrameType::Snapshot);
  EXPECT_EQ(snap->symbol_id_, 7U);
  EXPECT_EQ(snap->sequence_, 1U);
  EXPECT_EQ(snap->bid_count_, 2U);
  EXPECT_EQ(snap->ask_count_, 1U);

  // Identical depth produces a 0-byte delta.
  EXPECT_EQ(EncodeDelta(7, 2, before, before, buf), 0U);

  // Change bid 100 quantity and remove bid 99; add ask 102.
  DepthSnapshot after{};
  after.bids_[0] = WireLevel{100, 15};
  after.bid_count_ = 1;
  after.asks_[0] = WireLevel{101, 5};
  after.asks_[1] = WireLevel{102, 8};
  after.ask_count_ = 2;

  const std::size_t delta_len = EncodeDelta(7, 2, after, before, buf);
  const auto delta = DecodeHeader(std::span{buf}.first(delta_len));
  ASSERT_TRUE(delta.has_value());
  EXPECT_EQ(delta->type_, FrameType::Delta);
  EXPECT_EQ(delta->bid_count_, 2U); // 100 updated + 99 zeroed
  EXPECT_EQ(delta->ask_count_, 1U); // 102 added

  const std::size_t hb_len = EncodeHeartbeat(42, buf);
  const auto hb = DecodeHeader(std::span{buf}.first(hb_len));
  ASSERT_TRUE(hb.has_value());
  EXPECT_EQ(hb->type_, FrameType::Heartbeat);
  EXPECT_EQ(hb->sequence_, 42U);
}

TEST(MdRingTest, WrapAroundAndOverrunDetection)
{
  BroadcastRing ring{256};
  std::array<std::byte, kFrameBytesMax> tmp{};
  for (std::uint64_t seq = 0; seq < 300; ++seq)
  {
    const std::size_t len = EncodeHeartbeat(seq, ring.AcquireWriteBuffer());
    ring.Commit(len);
  }
  EXPECT_EQ(ring.WriteSeq(), 300U);
  EXPECT_TRUE(ring.IsOverrun(0));
  EXPECT_FALSE(ring.IsOverrun(299));

  const auto latest = ring.Read(299);
  std::memcpy(tmp.data(), latest.data(), latest.size());
  const auto decoded = DecodeHeader(std::span{tmp}.first(latest.size()));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->sequence_, 299U);
}

TEST(MdBookChannelTest, ConcurrentTripleBufferHandoff)
{
  BookChannel channel{};
  constexpr std::uint64_t kIterations = 50'000;
  std::jthread producer{[&channel]
                        {
                          for (std::uint64_t i = 1; i <= kIterations; ++i)
                          {
                            DepthSnapshot snap{};
                            snap.bids_[0] = WireLevel{static_cast<std::int64_t>(i), i * 10};
                            snap.bid_count_ = 1;
                            channel.Publish(snap);
                          }
                        }};

  std::uint64_t last_seen = 0;
  DepthSnapshot read{};
  while (last_seen < kIterations)
  {
    if (channel.TryTake(read))
    {
      ASSERT_EQ(read.bid_count_, 1U);
      const auto price = static_cast<std::uint64_t>(read.bids_[0].price_ticks_);
      EXPECT_GT(price, last_seen);
      EXPECT_EQ(read.bids_[0].quantity_, price * 10);
      last_seen = price;
    }
  }
}

TEST(MdExecTest, TimeoutCompletesAndCancelsCleanly)
{
  auto sched = IoUringScheduler::Create(32, 64);
  ASSERT_TRUE(sched.has_value());
  ASSERT_TRUE(sched->Enable().has_value());

  struct FlagReceiver
  {
    bool *valued_ = nullptr;
    bool *stopped_ = nullptr;
    void SetValue() noexcept { *valued_ = true; }
    void SetError(int) noexcept {}
    void SetStopped() noexcept { *stopped_ = true; }
  };

  bool fired = false;
  bool cancelled = false;
  const TimeoutSender fast{.sched_ = &*sched, .delay_ = std::chrono::milliseconds{2}};
  auto op1 = fast.Connect(FlagReceiver{.valued_ = &fired, .stopped_ = &cancelled});
  op1.Start();
  for (int i = 0; i < 20 && !fired; ++i)
  {
    static_cast<void>(sched->PollOnce(std::chrono::milliseconds{5}));
  }
  EXPECT_TRUE(fired);
  EXPECT_FALSE(cancelled);

  bool fired2 = false;
  bool cancelled2 = false;
  const TimeoutSender slow{.sched_ = &*sched, .delay_ = std::chrono::seconds{10}};
  auto op2 = slow.Connect(FlagReceiver{.valued_ = &fired2, .stopped_ = &cancelled2});
  op2.Start();
  op2.RequestCancel();
  for (int i = 0; i < 20 && sched->InFlightCount() > 0; ++i)
  {
    static_cast<void>(sched->PollOnce(std::chrono::milliseconds{5}));
  }
  EXPECT_FALSE(fired2);
  EXPECT_TRUE(cancelled2);
  EXPECT_EQ(sched->InFlightCount(), 0U);
}

TEST(MdPublisherTest, LiveSnapshotAndDeltaFanOut)
{
  PublisherConfig cfg{};
  cfg.symbol_ids_ = {1, 2};
  cfg.publish_interval_ = std::chrono::milliseconds{1};
  cfg.heartbeat_interval_ = std::chrono::seconds{5};
  auto pub = FastMarketDataPublisher::Create(cfg);
  ASSERT_TRUE(pub.has_value()) << pub.error();

  std::jthread runner = (*pub)->Start();
  const UniqueFd client_a = ConnectLoopback((*pub)->Port());
  const UniqueFd client_b = ConnectLoopback((*pub)->Port());

  std::array<std::byte, kFrameBytesMax> buf{};
  for (int fd : {client_a.Get(), client_b.Get()})
  {
    const auto s1 = ReadOneFrame(fd, buf);
    const auto s2 = ReadOneFrame(fd, buf);
    ASSERT_TRUE(s1.has_value());
    ASSERT_TRUE(s2.has_value());
    EXPECT_EQ(s1->type_, FrameType::Snapshot);
    EXPECT_EQ(s1->symbol_id_, 1U);
    EXPECT_EQ(s2->type_, FrameType::Snapshot);
    EXPECT_EQ(s2->symbol_id_, 2U);
  }

  DepthSnapshot update{};
  update.bids_[0] = WireLevel{500, 25};
  update.bid_count_ = 1;
  (*pub)->Channel(0).Publish(update);

  for (int fd : {client_a.Get(), client_b.Get()})
  {
    const auto delta = ReadOneFrame(fd, buf);
    ASSERT_TRUE(delta.has_value());
    EXPECT_EQ(delta->type_, FrameType::Delta);
    EXPECT_EQ(delta->symbol_id_, 1U);
    EXPECT_EQ(delta->sequence_, 1U);
    EXPECT_EQ(delta->bid_count_, 1U);
  }

  runner.request_stop();
  runner.join();
  EXPECT_GE((*pub)->Stats().subscribers_accepted_, 2U);
  EXPECT_GE((*pub)->Stats().frames_published_, 1U);
}

} // namespace
} // namespace mex::md_proto
