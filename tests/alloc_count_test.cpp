#include "book.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "market_data.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <variant>
#include <vector>

static_assert(!std::is_polymorphic_v<mex::Book>);
static_assert(!std::is_polymorphic_v<mex::PriceLadder>);
static_assert(!std::is_polymorphic_v<mex::OrderNode>);
static_assert(!std::is_polymorphic_v<mex::PriceLevel>);
static_assert(!std::is_polymorphic_v<mex::Fill>);
static_assert(!std::is_polymorphic_v<mex::SubmitResult>);
static_assert(!std::is_polymorphic_v<mex::Engine>);
static_assert(!std::is_polymorphic_v<mex::ClientOrderIndex>);

namespace
{

std::atomic<bool> g_count_news{false};
std::atomic<std::uint64_t> g_new_calls{0};

void NoteNew()
{
  if (g_count_news.load(std::memory_order_relaxed))
  {
    g_new_calls.fetch_add(1, std::memory_order_relaxed);
  }
}

} // namespace

void *operator new(std::size_t p_size)
{
  NoteNew();
  if (p_size == 0)
  {
    p_size = 1;
  }
  void *memory = std::malloc(p_size);
  if (memory == nullptr)
  {
    std::abort();
  }
  return memory;
}

void *operator new(std::size_t p_size, const std::nothrow_t &) noexcept
{
  NoteNew();
  if (p_size == 0)
  {
    p_size = 1;
  }
  return std::malloc(p_size);
}

void *operator new(std::size_t p_size, std::align_val_t p_alignment)
{
  NoteNew();
  if (p_size == 0)
  {
    p_size = 1;
  }
  void *memory = nullptr;
  if (posix_memalign(&memory, static_cast<std::size_t>(p_alignment), p_size) != 0)
  {
    std::abort();
  }
  return memory;
}

void *operator new(std::size_t p_size, std::align_val_t p_alignment,
                   const std::nothrow_t &) noexcept
{
  NoteNew();
  if (p_size == 0)
  {
    p_size = 1;
  }
  void *memory = nullptr;
  if (posix_memalign(&memory, static_cast<std::size_t>(p_alignment), p_size) != 0)
  {
    return nullptr;
  }
  return memory;
}

void *operator new[](std::size_t p_size) { return ::operator new(p_size); }

void *operator new[](std::size_t p_size, const std::nothrow_t &p_tag) noexcept
{
  return ::operator new(p_size, p_tag);
}

void *operator new[](std::size_t p_size, std::align_val_t p_alignment)
{
  return ::operator new(p_size, p_alignment);
}

void *operator new[](std::size_t p_size, std::align_val_t p_alignment,
                     const std::nothrow_t &p_tag) noexcept
{
  return ::operator new(p_size, p_alignment, p_tag);
}

void operator delete(void *p_memory) noexcept { std::free(p_memory); }

void operator delete(void *p_memory, std::size_t) noexcept { std::free(p_memory); }

void operator delete(void *p_memory, std::align_val_t) noexcept { std::free(p_memory); }

void operator delete(void *p_memory, std::size_t, std::align_val_t) noexcept
{
  std::free(p_memory);
}

void operator delete(void *p_memory, const std::nothrow_t &) noexcept { std::free(p_memory); }

void operator delete(void *p_memory, std::align_val_t, const std::nothrow_t &) noexcept
{
  std::free(p_memory);
}

void operator delete[](void *p_memory) noexcept { std::free(p_memory); }

void operator delete[](void *p_memory, std::size_t) noexcept { std::free(p_memory); }

void operator delete[](void *p_memory, std::align_val_t p_alignment) noexcept
{
  ::operator delete(p_memory, p_alignment);
}

void operator delete[](void *p_memory, std::size_t, std::align_val_t p_alignment) noexcept
{
  ::operator delete(p_memory, p_alignment);
}

void operator delete[](void *p_memory, const std::nothrow_t &) noexcept { std::free(p_memory); }

void operator delete[](void *p_memory, std::align_val_t p_alignment,
                       const std::nothrow_t &) noexcept
{
  ::operator delete(p_memory, p_alignment);
}

namespace
{
std::uint64_t Next(std::uint64_t &p_state)
{
  p_state ^= p_state << 7U;
  p_state ^= p_state >> 9U;
  p_state ^= p_state << 8U;
  return p_state;
}

void RemoveFilled(std::vector<mex::OrderId> &p_live, std::span<const mex::Fill> p_fills)
{
  // Makers removed by this submit are no longer live. Drop them without
  // allocating: swap-remove by value.
  for (const mex::Fill &fill : p_fills)
  {
    if (!fill.maker_removed_)
    {
      continue;
    }
    for (std::size_t j = 0; j < p_live.size(); ++j)
    {
      // The new resting order (if any) may carry the same id as a removed
      // maker, and it is not in `p_live` yet, so any match here is the maker.
      if (p_live[j] == fill.maker_id_)
      {
        p_live[j] = p_live.back();
        p_live.pop_back();
        break;
      }
    }
  }
}

mex::SubmitResult Submit(mex::Book &p_book, std::uint64_t &p_state, std::uint64_t p_pick,
                         std::uint32_t p_levels)
{
  const mex::Side side = (Next(p_state) & 1U) == 0U ? mex::Side::Buy : mex::Side::Sell;
  mex::SubmitResult result;
  if ((p_pick % 11U) == 0U)
  {
    result = p_book.SubmitMarketOrder(
        side, mex::Quantity{static_cast<std::uint32_t>(1 + Next(p_state) % 4U)});
  }
  else
  {
    // Prices 0..63 for both sides, so buys and sells cross regularly.
    const mex::Price price{static_cast<std::int64_t>(Next(p_state) % p_levels)};
    result = p_book.SubmitLimitOrder(
        side, price, mex::Quantity{static_cast<std::uint32_t>(1 + Next(p_state) % 4U)});
  }

  return result;
}
} // namespace

TEST(AllocCount, TwoMillionMixedOpsDoNotCallOperatorNew)
{
  constexpr std::uint32_t kCapacity = 4096;
  constexpr std::uint32_t kLevels = 64;
  constexpr std::uint32_t kOps = 2000000;

  mex::Book book(kCapacity, kLevels);
  std::vector<mex::OrderId> live;
  live.reserve(kCapacity);

  std::uint64_t state = 0xcafef00d1234ULL;

  // Tracking which ids are live is the test's job, not the book's: a fill with
  // maker_removed_ frees a slot, and Rest may reuse that id in the same submit.
  // So the live list is rebuilt from what the book still reports as resting.
  std::uint64_t fills_seen = 0;
  std::uint64_t crossing_submits = 0;

  g_new_calls.store(0, std::memory_order_relaxed);
  g_count_news.store(true, std::memory_order_relaxed);

  for (std::uint32_t i = 0; i < kOps; ++i)
  {
    const std::uint64_t pick = Next(state);
    const bool cancel = !live.empty() && (pick % 5U) == 0U;
    if (cancel)
    {
      const std::size_t index = static_cast<std::size_t>(Next(state) % live.size());
      if (!book.CancelOrder(live[index]))
      {
        g_count_news.store(false, std::memory_order_relaxed);
        FAIL() << "cancel of a live order failed at op " << i;
      }
      live[index] = live.back();
      live.pop_back();
      continue;
    }

    const auto result = Submit(book, state, pick, kLevels);
    const std::size_t fills = book.Fills().size();
    fills_seen += fills;
    crossing_submits += fills > 0 ? 1U : 0U;

    RemoveFilled(live, book.Fills());
    if (result.order_id_ != mex::kInvalidOrderId)
    {
      live.push_back(result.order_id_);
    }
  }

  g_count_news.store(false, std::memory_order_relaxed);
  const std::uint64_t news = g_new_calls.load(std::memory_order_relaxed);
  EXPECT_EQ(news, 0u) << "operator new called " << news
                      << " times over 2M mixed operations after Book construction (expected 0)";
  // The workload must actually match, or this test says nothing about the fill buffer.
  EXPECT_GT(crossing_submits, std::uint64_t{100000});
  EXPECT_GT(fills_seen, std::uint64_t{100000});
}

namespace
{

// The engine test binds a market feed for symbol 1, as mex_exchange runs with
// --market-data-port. Port 0 lets the kernel pick a free port.
mex::Config FeedConfig()
{
  mex::Config config{};
  config.symbols_.push_back(
      {.symbol_id_ = 1, .min_price_ = mex::Price{1}, .max_price_ = mex::Price{1'000'000}});
  config.gateway_.listen_address_ = "127.0.0.1";
  return config;
}

} // namespace

TEST(AllocCount, EngineCommandsDoNotCallOperatorNew)
{
  constexpr std::uint32_t kOps = 200000;
  const mex::BookConfig config{.symbol_id_ = 1, .max_orders_ = 256, .max_price_levels_ = 32};
  mex::SpscQueue<mex::Command> inbound{1024};
  mex::SpscQueue<mex::Report> outbound{1024};
  constexpr std::size_t kSessionCount = 2;
  mex::Engine engine{std::span<const mex::BookConfig>{&config, 1}, kSessionCount, inbound,
                     outbound};
  auto publisher = mex::MarketDataPublisher::Create(FeedConfig(), 0);
  ASSERT_TRUE(publisher.has_value()) << publisher.error();
  engine.SetMarketData(*publisher);
  std::uint64_t state = 0x1234cafef00dULL;

  std::uint64_t fills = 0;

  g_new_calls.store(0, std::memory_order_relaxed);
  g_count_news.store(true, std::memory_order_relaxed);

  for (std::uint32_t i = 0; i < kOps; ++i)
  {
    // Small id space per session, so duplicates, unknown ids, and replaces all occur.
    // One request in 16 repeats the number of the command before it.
    const mex::wire::RequestNumber request{i + (Next(state) % 16U == 0U ? 0U : 1U)};
    mex::Command command{.op_number_ = mex::OpNumber{std::uint64_t{i} + 1},
                         .session_id_ = static_cast<mex::SessionId>(Next(state) % kSessionCount)};
    const mex::wire::ClientOrderId id = Next(state) % 128U;
    const mex::Price price{static_cast<std::int64_t>(100 + Next(state) % 16U)};
    const mex::Quantity qty{static_cast<std::uint32_t>(1 + Next(state) % 8U)};
    const std::uint64_t pick = Next(state) % 10U;
    if (pick < 6U)
    {
      command.order_ = mex::wire::NewOrder{
          .request_number_ = request,
          .client_order_id_ = id,
          .symbol_id_ = 1,
          .side_ = (Next(state) & 1U) == 0U ? mex::Side::Buy : mex::Side::Sell,
          .type_ = pick == 0U ? mex::wire::OrderType::Market : mex::wire::OrderType::Limit,
          .price_ = price,
          .qty_ = qty};
    }
    else if (pick < 8U)
    {
      command.order_ =
          mex::wire::Cancel{.request_number_ = request, .client_order_id_ = id, .symbol_id_ = 1};
    }
    else
    {
      command.order_ = mex::wire::Replace{.request_number_ = request,
                                          .client_order_id_ = id,
                                          .symbol_id_ = 1,
                                          .new_price_ = price,
                                          .new_total_qty_ = qty};
    }
    if (!inbound.TryPush(command) || !engine.ProcessOne())
    {
      g_count_news.store(false, std::memory_order_relaxed);
      FAIL() << "command " << i << " was not processed";
    }
    while (const std::optional<mex::Report> report = outbound.TryPop())
    {
      fills += std::holds_alternative<mex::wire::Fill>(report->report_) ? 1U : 0U;
    }
  }

  g_count_news.store(false, std::memory_order_relaxed);
  const std::uint64_t news = g_new_calls.load(std::memory_order_relaxed);
  EXPECT_EQ(news, 0u) << "operator new called " << news << " times after Engine construction";
  EXPECT_GT(fills, std::uint64_t{10000});
}
