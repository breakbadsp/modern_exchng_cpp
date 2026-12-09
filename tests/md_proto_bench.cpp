#include "md_proto/md_publisher.hpp"
#include "md_proto/md_ring.hpp"
#include "md_proto/md_wire.hpp"

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <print>
#include <sys/socket.h>
#include <thread>
#include <vector>

namespace
{

using Clock = std::chrono::steady_clock;
using mex::md_proto::BookChannel;
using mex::md_proto::BroadcastRing;
using mex::md_proto::DepthSnapshot;
using mex::md_proto::EncodeDelta;
using mex::md_proto::FastMarketDataPublisher;
using mex::md_proto::FrameHeader;
using mex::md_proto::kDepthLevelsMax;
using mex::md_proto::kFrameBytesMax;
using mex::md_proto::PublisherConfig;
using mex::md_proto::WireLevel;

[[nodiscard]] DepthSnapshot MakeBook(std::int64_t p_mid, std::uint64_t p_qty_base) noexcept
{
  DepthSnapshot snap{};
  snap.bid_count_ = static_cast<std::uint8_t>(kDepthLevelsMax);
  snap.ask_count_ = static_cast<std::uint8_t>(kDepthLevelsMax);
  for (std::size_t i = 0; i < kDepthLevelsMax; ++i)
  {
    const auto step = static_cast<std::int64_t>(i);
    snap.bids_[i] = WireLevel{p_mid - step, p_qty_base + i};
    snap.asks_[i] = WireLevel{p_mid + 1 + step, p_qty_base + i};
  }
  return snap;
}

void BenchPublishChannel(std::uint64_t p_iterations)
{
  BookChannel channel{};
  const DepthSnapshot snap = MakeBook(10'000, 100);
  const auto start = Clock::now();
  for (std::uint64_t i = 0; i < p_iterations; ++i)
  {
    channel.Publish(snap);
  }
  const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
  const double ns_per_op = (elapsed * 1e9) / static_cast<double>(p_iterations);
  const double mops = (static_cast<double>(p_iterations) / elapsed) / 1e6;
  std::println("1. BookChannel::Publish (20x20 depth): {:.1f} ns/op ({:.2f} M ops/s)", ns_per_op,
               mops);
}

void BenchDiffEncodeAndRing(std::uint64_t p_iterations)
{
  BroadcastRing ring{4096};
  const DepthSnapshot book_a = MakeBook(10'000, 100);
  DepthSnapshot book_b = book_a;
  book_b.bids_[0].quantity_ += 7;
  book_b.asks_[0].quantity_ += 3;

  std::uint64_t total_bytes = 0;
  const auto start = Clock::now();
  for (std::uint64_t i = 0; i < p_iterations; ++i)
  {
    const DepthSnapshot &now = (i & 1U) == 0 ? book_b : book_a;
    const DepthSnapshot &before = (i & 1U) == 0 ? book_a : book_b;
    const std::size_t bytes = EncodeDelta(1, i + 1, now, before, ring.AcquireWriteBuffer());
    ring.Commit(bytes);
    total_bytes += bytes;
  }
  const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
  const double ns_per_frame = (elapsed * 1e9) / static_cast<double>(p_iterations);
  const double mframes = (static_cast<double>(p_iterations) / elapsed) / 1e6;
  std::println("2. Diff + Binary Encode + Ring Commit: {:.1f} ns/frame ({:.2f} M frames/s, {} B)",
               ns_per_frame, mframes, total_bytes / p_iterations);
}

[[nodiscard]] mex::UniqueFd ConnectClient(std::uint16_t p_port)
{
  mex::UniqueFd sock{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  if (!sock.IsOpen())
  {
    return {};
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(p_port);
  static_cast<void>(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr));
  if (::connect(sock.Get(), reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0)
  {
    return {};
  }
  return sock;
}

void BenchLoopbackFanOut(std::size_t p_clients, std::uint64_t p_updates)
{
  PublisherConfig cfg{};
  cfg.symbol_ids_ = {1};
  cfg.publish_interval_ = std::chrono::microseconds{50};
  cfg.heartbeat_interval_ = std::chrono::seconds{60};
  auto pub = FastMarketDataPublisher::Create(cfg);
  if (!pub.has_value())
  {
    std::println(stderr, "publisher create failed: {}", pub.error());
    return;
  }
  std::jthread runner = (*pub)->Start();

  std::vector<mex::UniqueFd> clients;
  clients.reserve(p_clients);
  for (std::size_t i = 0; i < p_clients; ++i)
  {
    clients.push_back(ConnectClient((*pub)->Port()));
  }

  std::atomic<std::uint64_t> bytes_received{0};
  std::atomic<bool> done{false};
  std::vector<std::jthread> readers;
  readers.reserve(p_clients);
  for (std::size_t i = 0; i < p_clients; ++i)
  {
    readers.emplace_back(
        [fd = clients[i].Get(), &bytes_received, &done]
        {
          std::array<std::byte, 4096> buf{};
          while (!done.load(std::memory_order_relaxed))
          {
            const ssize_t n = ::recv(fd, buf.data(), buf.size(), MSG_DONTWAIT);
            if (n > 0)
            {
              bytes_received.fetch_add(static_cast<std::uint64_t>(n), std::memory_order_relaxed);
            }
            else
            {
              std::this_thread::yield();
            }
          }
        });
  }

  const auto start = Clock::now();
  for (std::uint64_t i = 1; i <= p_updates; ++i)
  {
    (*pub)->Channel(0).Publish(MakeBook(10'000, i));
    std::this_thread::sleep_for(std::chrono::microseconds{60});
  }
  std::this_thread::sleep_for(std::chrono::milliseconds{20});
  const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();

  done.store(true, std::memory_order_relaxed);
  readers.clear();
  runner.request_stop();
  runner.join();

  const auto stats = (*pub)->Stats();
  std::println("3. Loopback io_uring Fan-Out ({} clients): {} frames published, {} B sent, "
               "{} B received in {:.3f} s",
               p_clients, stats.frames_published_, stats.bytes_sent_, bytes_received.load(),
               elapsed);
}

} // namespace

int main()
{
  BenchPublishChannel(2'000'000);
  BenchDiffEncodeAndRing(2'000'000);
  BenchLoopbackFanOut(8, 200);
  return 0;
}
