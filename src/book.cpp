#include "book.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>

namespace mex
{
namespace
{

[[nodiscard]] bool IsBuy(Side p_side) { return p_side == Side::Buy; }

[[nodiscard]] bool IsSell(Side p_side) { return p_side == Side::Sell; }

[[nodiscard]] Side Opposite(Side p_side) { return IsBuy(p_side) ? Side::Sell : Side::Buy; }

// Bids are stored low to high, asks high to low, so the best price is always back().
// Reverse linear scan for tiny ladders (<= 2 cache lines), then best-price check
// and branchless binary search for deeper ladders.
template <bool Ascending>
[[nodiscard]] std::uint32_t FindPrice(const PriceLevel *p_levels, std::uint32_t p_count,
                                      Price p_price)
{
  constexpr std::uint32_t kLinearCutoff = 4;
  if (p_count <= kLinearCutoff)
  {
    std::uint32_t index = p_count;
    while (index > 0)
    {
      const Price current = p_levels[index - 1].price_;
      if (Ascending ? (current < p_price) : (current > p_price))
      {
        return index;
      }
      --index;
    }
    return 0;
  }
  const Price best = p_levels[p_count - 1].price_;
  if (Ascending ? (p_price >= best) : (p_price <= best))
  {
    return p_price == best ? p_count - 1 : p_count;
  }
  const PriceLevel *base = p_levels;
  std::uint32_t len = p_count - 1;
  while (len > 1)
  {
    const std::uint32_t half = len >> 1U;
    const bool advance = Ascending ? (base[half].price_ < p_price) : (base[half].price_ > p_price);
    base += advance ? half : 0;
    len -= half;
  }
  if (len == 1)
  {
    const bool advance = Ascending ? (base[0].price_ < p_price) : (base[0].price_ > p_price);
    base += advance ? 1 : 0;
  }
  return static_cast<std::uint32_t>(base - p_levels);
}

[[nodiscard]] std::uint32_t FindLevel(const PriceLadder &p_levels, Price p_price, Side p_side)
{
  const auto count = static_cast<std::uint32_t>(p_levels.size());
  return IsBuy(p_side) ? FindPrice<true>(p_levels.begin(), count, p_price)
                       : FindPrice<false>(p_levels.begin(), count, p_price);
}

[[nodiscard]] bool Crosses(Side p_aggressor, Price p_limit_price, Price p_maker_price)
{
  return IsBuy(p_aggressor) ? p_limit_price >= p_maker_price : p_limit_price <= p_maker_price;
}

[[nodiscard]] SubmitResult Accepted(Quantity p_filled_qty, Quantity p_remaining, OrderId p_order_id)
{
  contract_assert(p_order_id == kInvalidOrderId || p_remaining > Quantity{});
  return {.status_ = SubmitStatus::Accepted,
          .filled_qty_ = p_filled_qty,
          .remaining_ = p_remaining,
          .order_id_ = p_order_id};
}

[[nodiscard]] SubmitResult Rejected(Quantity p_remaining) { return {.remaining_ = p_remaining}; }

void UnlinkNode(OrderNode *p_pool, std::uint32_t p_pool_size, PriceLevel &p_level,
                OrderId p_order_id)
{
  contract_assert(p_level.order_count_ > 0);
  OrderNode &node = p_pool[p_order_id];
  contract_assert(node.prev_ == kInvalidOrderId || p_level.head_ != p_order_id);
  contract_assert(node.next_ == kInvalidOrderId || p_level.tail_ != p_order_id);
  contract_assert(node.prev_ != kInvalidOrderId || p_level.head_ == p_order_id);
  contract_assert(node.next_ != kInvalidOrderId || p_level.tail_ == p_order_id);

  if (node.prev_ != kInvalidOrderId)
  {
    contract_assert(node.prev_ < p_pool_size);
    p_pool[node.prev_].next_ = node.next_;
  }
  else
  {
    p_level.head_ = node.next_;
  }

  if (node.next_ != kInvalidOrderId)
  {
    contract_assert(node.next_ < p_pool_size);
    p_pool[node.next_].prev_ = node.prev_;
  }
  else
  {
    p_level.tail_ = node.prev_;
  }
}

void ReleaseSlot(OrderNode *p_pool, std::uint32_t p_pool_size, OrderId *p_free_ids,
                 std::uint32_t &p_free_count, OrderId p_order_id)
{
  contract_assert(p_free_count < p_pool_size);
  OrderNode &node = p_pool[p_order_id];
  node.quantity_ = Quantity{};
  node.prev_ = kInvalidOrderId;
  node.next_ = kInvalidOrderId;
  p_free_ids[p_free_count] = p_order_id;
  ++p_free_count;
}

void RecordFill(Fill *p_fills, std::uint32_t p_capacity, std::uint32_t &p_count, OrderId p_maker_id,
                Price p_price, Quantity p_quantity, Side p_side, bool p_maker_removed)
{
  contract_assert(p_count < p_capacity);
  contract_assert(p_quantity > Quantity{});
  std::construct_at(p_fills + p_count,
                    Fill{p_maker_id, p_price, p_quantity, p_side, p_maker_removed});
  ++p_count;
}

// One FIFO head fill. Leaves control of emptying the level to the caller.
void FillHead(OrderNode *p_pool, std::uint32_t p_pool_size, PriceLevel &p_level, Fill *p_fills,
              std::uint32_t p_fills_capacity, std::uint32_t &p_fill_count, OrderId *p_free_ids,
              std::uint32_t &p_free_count, Quantity &p_remaining)
{
  const OrderId maker_id = p_level.head_;
  contract_assert(maker_id < p_pool_size);
  OrderNode &maker = p_pool[maker_id];
  contract_assert(maker.quantity_ > Quantity{});
  contract_assert(p_level.total_qty_ >= maker.quantity_.units_);

  const Quantity fill_qty = p_remaining < maker.quantity_ ? p_remaining : maker.quantity_;
  maker.quantity_ -= fill_qty;
  p_level.total_qty_ -= fill_qty.units_;
  p_remaining -= fill_qty;
  const bool removed = maker.quantity_ == Quantity{};
  RecordFill(p_fills, p_fills_capacity, p_fill_count, maker_id, p_level.price_, fill_qty,
             maker.side_, removed);

  if (removed)
  {
    contract_assert(maker.prev_ == kInvalidOrderId);
    const OrderId next = maker.next_;
    contract_assert((next == kInvalidOrderId) == (p_level.tail_ == maker_id));
    p_level.head_ = next;
    if (next != kInvalidOrderId)
    {
      contract_assert(next < p_pool_size);
      p_pool[next].prev_ = kInvalidOrderId;
    }
    else
    {
      p_level.tail_ = kInvalidOrderId;
    }
    contract_assert(p_level.order_count_ > 0);
    --p_level.order_count_;
    ReleaseSlot(p_pool, p_pool_size, p_free_ids, p_free_count, maker_id);
  }
}

void AppendToLevel(OrderNode *p_pool, std::uint32_t p_pool_size, PriceLevel &p_level,
                   OrderId p_order_id, Quantity p_quantity)
{
  contract_assert(p_level.order_count_ > 0);
  contract_assert(p_level.tail_ < p_pool_size);
  OrderNode &node = p_pool[p_order_id];
  node.prev_ = p_level.tail_;
  p_pool[p_level.tail_].next_ = p_order_id;
  p_level.tail_ = p_order_id;
  contract_assert(p_level.total_qty_ <=
                  std::numeric_limits<std::uint64_t>::max() - p_quantity.units_);
  p_level.total_qty_ += p_quantity.units_;
  ++p_level.order_count_;
}

} // namespace

PriceLadder::PriceLadder(std::uint32_t p_capacity)
    : storage_(p_capacity), size_(0), capacity_(p_capacity)
{
}

bool PriceLadder::empty() const { return size_ == 0; }

std::size_t PriceLadder::size() const { return size_; }

std::uint32_t PriceLadder::Capacity() const { return capacity_; }

PriceLevel &PriceLadder::operator[](std::size_t p_index) { return storage_[p_index]; }

const PriceLevel &PriceLadder::operator[](std::size_t p_index) const { return storage_[p_index]; }

PriceLevel &PriceLadder::front() { return storage_[0]; }

const PriceLevel &PriceLadder::front() const { return storage_[0]; }

PriceLevel &PriceLadder::back() { return storage_[size_ - 1]; }

const PriceLevel &PriceLadder::back() const { return storage_[size_ - 1]; }

PriceLevel *PriceLadder::begin() { return storage_.get(); }

PriceLevel *PriceLadder::end() { return storage_.get() + size_; }

const PriceLevel *PriceLadder::begin() const { return storage_.get(); }

const PriceLevel *PriceLadder::end() const { return storage_.get() + size_; }

void PriceLadder::Insert(std::uint32_t p_index, PriceLevel p_level)
{
  PriceLevel *const data = storage_.get();
  if (p_index < size_)
  {
    const std::size_t tail = size_ - p_index;
    std::memmove(data + p_index + 1, data + p_index, tail * sizeof(PriceLevel));
  }
  std::construct_at(data + p_index, p_level);
  ++size_;
}

void PriceLadder::Erase(std::uint32_t p_index)
{
  PriceLevel *const data = storage_.get();
  if (p_index + 1 < size_)
  {
    const std::size_t tail = size_ - (p_index + 1);
    std::memmove(data + p_index, data + p_index + 1, tail * sizeof(PriceLevel));
  }
  --size_;
}

void PriceLadder::PopBack() { --size_; }

Book::Book(std::uint32_t p_max_orders, std::uint32_t p_max_price_levels)
    : pool_(p_max_orders), pool_size_(p_max_orders),
      free_ids_(std::make_unique_for_overwrite<OrderId[]>(p_max_orders)), free_count_(p_max_orders),
      bids_(p_max_price_levels), asks_(p_max_price_levels), max_price_levels_(p_max_price_levels),
      // One fill per distinct maker. Every maker is a resting order, so the
      // buffer cannot exceed max_orders (tight: one market order can take
      // every slot). The overflow check is a contract; bench_book ignores
      // contracts, so this size is what keeps that path in bounds.
      fills_(p_max_orders), fill_count_(0)
{
  AdviseHugePages(pool_.get(), std::size_t{p_max_orders} * sizeof(OrderNode));
  contract_assert(bids_.Capacity() == p_max_price_levels);
  contract_assert(asks_.Capacity() == p_max_price_levels);
  for (std::uint32_t i = 0; i < p_max_orders; ++i)
  {
    std::construct_at(pool_.get() + i);
    free_ids_[i] = i;
    contract_assert(pool_[i].quantity_ == Quantity{});
  }
}

SubmitResult Book::SubmitLimitOrder(Side p_side, Price p_price, const Quantity p_quantity)
{
  fill_count_ = 0;
  contract_assert(IsBuy(p_side) || IsSell(p_side));
  if (p_quantity == Quantity{})
  {
    return Rejected(Quantity{});
  }

  // A limit order that does not cross skips the Match call. This measured
  // faster for resting orders and slower for crossing ones (docs/client-profile.md).
  const PriceLadder &makers = Levels(Opposite(p_side));
  const bool crosses = !makers.empty() && Crosses(p_side, p_price, makers.back().price_);
  const Quantity filled = crosses ? Match(p_side, &p_price, p_quantity) : Quantity{};
  const Quantity remaining = p_quantity - filled;
  if (remaining == Quantity{})
  {
    return Accepted(filled, Quantity{}, kInvalidOrderId);
  }

  // Matching runs first because a fill can free the slot or the level this
  // remainder needs. Rest checks for room before it changes the book, so a
  // reject with no fills has not changed the book. A partial fill that then
  // cannot rest keeps the fills and drops the rest.
  const OrderId order_id = Rest(p_side, p_price, remaining);
  if (order_id == kInvalidOrderId && filled == Quantity{})
  {
    return Rejected(p_quantity);
  }
  return Accepted(filled, remaining, order_id);
}

SubmitResult Book::SubmitMarketOrder(Side p_side, const Quantity p_quantity)
{
  fill_count_ = 0;
  contract_assert(IsBuy(p_side) || IsSell(p_side));
  if (p_quantity == Quantity{})
  {
    return Rejected(Quantity{});
  }

  const Quantity filled = Match(p_side, nullptr, p_quantity);
  if (filled == Quantity{})
  {
    return Rejected(Quantity{});
  }

  // A market order never rests. Unfilled quantity is cancelled.
  return Accepted(filled, Quantity{}, kInvalidOrderId);
}

bool Book::CancelOrder(const OrderId p_order_id)
{
  if (!IsResting(p_order_id))
  {
    return false;
  }

  RemoveOrder(p_order_id, LevelIndex(p_order_id));
  return true;
}

void Book::RemoveOrder(OrderId p_order_id, std::uint32_t p_level_index)
{
  OrderNode &node = pool_[p_order_id];
  PriceLadder &levels = Levels(node.side_);
  PriceLevel &level = levels[p_level_index];
  contract_assert(level.total_qty_ >= node.quantity_.units_);
  UnlinkNode(pool_.get(), pool_size_, level, p_order_id);
  level.total_qty_ -= node.quantity_.units_;
  --level.order_count_;
  ReleaseSlot(pool_.get(), pool_size_, free_ids_.get(), free_count_, p_order_id);

  if (level.order_count_ == 0)
  {
    contract_assert(level.head_ == kInvalidOrderId);
    contract_assert(level.tail_ == kInvalidOrderId);
    contract_assert(level.total_qty_ == 0);
    levels.Erase(p_level_index);
  }
}

bool Book::ReduceOrder(const OrderId p_order_id, const Quantity p_new_quantity)
{
  if (!IsResting(p_order_id))
  {
    return false;
  }
  OrderNode &node = pool_[p_order_id];
  if (p_new_quantity >= node.quantity_)
  {
    return false;
  }

  PriceLevel &level = Levels(node.side_)[LevelIndex(p_order_id)];
  const Quantity removed = node.quantity_ - p_new_quantity;
  contract_assert(level.total_qty_ > removed.units_);
  level.total_qty_ -= removed.units_;
  node.quantity_ = p_new_quantity;
  return true;
}

SubmitResult Book::ReplaceOrder(const OrderId p_order_id, Price p_new_price,
                                const Quantity p_new_quantity)
{
  fill_count_ = 0;
  if (!IsResting(p_order_id))
  {
    return Rejected(p_new_quantity);
  }

  const Side side = pool_[p_order_id].side_;
  const Price old_price = pool_[p_order_id].price_;
  PriceLadder &levels = Levels(side);
  const std::uint32_t old_index = LevelIndex(p_order_id);
  const auto level_count = static_cast<std::uint32_t>(levels.size());
  std::uint32_t index = old_index;
  if (p_new_price != old_price)
  {
    if (old_index + 1 < level_count && levels[old_index + 1].price_ == p_new_price)
    {
      index = old_index + 1;
    }
    else if (old_index > 0 && levels[old_index - 1].price_ == p_new_price)
    {
      index = old_index - 1;
    }
    else
    {
      index = FindLevel(levels, p_new_price, side);
    }
  }
  const bool removes_level = levels[old_index].order_count_ == 1;
  const bool level_exists = index < level_count && levels[index].price_ == p_new_price;
  // Reject before removing or matching, so capacity failure leaves both sides unchanged.
  if (!level_exists && !removes_level && levels.size() >= max_price_levels_)
  {
    return Rejected(p_new_quantity);
  }

  RemoveOrder(p_order_id, old_index);
  if (removes_level && old_index < index)
  {
    --index;
  }
  // Matching only changes the opposite ladder, so the adjusted index stays valid.
  // As in SubmitLimitOrder, a price that does not cross skips the Match call.
  const PriceLadder &makers = Levels(Opposite(side));
  const bool crosses = !makers.empty() && Crosses(side, p_new_price, makers.back().price_);
  const Quantity filled = crosses ? Match(side, &p_new_price, p_new_quantity) : Quantity{};
  const Quantity remaining = p_new_quantity - filled;
  if (remaining == Quantity{})
  {
    return Accepted(filled, Quantity{}, kInvalidOrderId);
  }
  // The removal freed a slot, and the check above kept room for the level.
  const OrderId order_id = RestAtLevel(side, p_new_price, remaining, index);
  contract_assert(order_id != kInvalidOrderId);
  return Accepted(filled, remaining, order_id);
}

const OrderNode &Book::Order(OrderId p_order_id) const { return pool_[p_order_id]; }

const PriceLadder &Book::Bids() const { return bids_; }

const PriceLadder &Book::Asks() const { return asks_; }

std::span<const Fill> Book::Fills() const
{
  return std::span<const Fill>(fills_.get(), fill_count_);
}

std::uint32_t Book::FreeSlotCount() const { return free_count_; }

std::span<const OrderId> Book::FreeSlots() const
{
  return std::span<const OrderId>(free_ids_.get(), free_count_);
}

std::uint32_t Book::MaxOrders() const { return pool_size_; }

bool Book::Restore(std::span<const RestingOrder> p_orders, std::span<const OrderId> p_free_slots)
{
  if (p_orders.size() > pool_size_ || p_free_slots.size() != pool_size_ - p_orders.size())
  {
    return false;
  }
  for (OrderId slot = 0; slot < pool_size_; ++slot)
  {
    pool_[slot] = OrderNode{};
  }
  while (!bids_.empty())
  {
    bids_.PopBack();
  }
  while (!asks_.empty())
  {
    asks_.PopBack();
  }
  fill_count_ = 0;
  free_count_ = 0;
  for (const RestingOrder &order : p_orders)
  {
    if (!RestoreOrder(order))
    {
      return false;
    }
  }
  if (!bids_.empty() && !asks_.empty() && bids_.back().price_ >= asks_.back().price_)
  {
    return false;
  }
  for (const OrderId slot : p_free_slots)
  {
    if (slot >= pool_size_ || pool_[slot].quantity_ != Quantity{} ||
        pool_[slot].prev_ != kInvalidOrderId)
    {
      return false;
    }
    // Mark free slots during validation to detect duplicate slots without allocation.
    pool_[slot].prev_ = slot;
    free_ids_[free_count_++] = slot;
  }
  for (const OrderId slot : p_free_slots)
  {
    pool_[slot].prev_ = kInvalidOrderId;
  }
  return true;
}

bool Book::RestoreOrder(const RestingOrder &p_order)
{
  if (p_order.slot_ >= pool_size_ || p_order.quantity_ == Quantity{} ||
      (p_order.side_ != Side::Buy && p_order.side_ != Side::Sell) ||
      (!asks_.empty() && p_order.side_ == Side::Buy))
  {
    return false;
  }
  OrderNode &node = pool_[p_order.slot_];
  if (node.quantity_ != Quantity{})
  {
    return false;
  }
  PriceLadder &levels = Levels(p_order.side_);
  if (!levels.empty() && (p_order.side_ == Side::Buy ? p_order.price_ < levels.back().price_
                                                     : p_order.price_ > levels.back().price_))
  {
    return false;
  }
  node =
      OrderNode{.price_ = p_order.price_, .quantity_ = p_order.quantity_, .side_ = p_order.side_};
  if (!levels.empty() && levels.back().price_ == p_order.price_)
  {
    AppendToLevel(pool_.get(), pool_size_, levels.back(), p_order.slot_, p_order.quantity_);
  }
  else
  {
    if (levels.size() == levels.Capacity())
    {
      return false;
    }
    levels.Insert(
        static_cast<std::uint32_t>(levels.size()),
        PriceLevel{p_order.price_, p_order.slot_, p_order.slot_, 1, p_order.quantity_.units_});
  }
  return true;
}

Quantity Book::Match(Side p_aggressor, const Price *p_limit_price, Quantity p_quantity)
{
  contract_assert(p_quantity > Quantity{});
  Quantity remaining = p_quantity;
  PriceLadder &levels = Levels(Opposite(p_aggressor));
  const std::uint32_t level_bound = max_price_levels_ == 0 ? 1 : max_price_levels_;
  std::uint32_t levels_seen = 0;
  std::uint32_t fills_seen = 0;

  while (remaining > Quantity{} && !levels.empty())
  {
    contract_assert(levels_seen < level_bound);
    ++levels_seen;

    PriceLevel &level = levels.back();
    if (p_limit_price != nullptr && !Crosses(p_aggressor, *p_limit_price, level.price_))
    {
      break;
    }

    while (remaining > Quantity{} && level.head_ != kInvalidOrderId)
    {
      contract_assert(fills_seen < pool_size_);
      ++fills_seen;
      FillHead(pool_.get(), pool_size_, level, fills_.get(), pool_size_, fill_count_,
               free_ids_.get(), free_count_, remaining);
    }

    contract_assert(level.head_ != kInvalidOrderId || level.order_count_ == 0);
    if (level.order_count_ == 0)
    {
      contract_assert(level.head_ == kInvalidOrderId);
      contract_assert(level.total_qty_ == 0);
      levels.PopBack();
    }
  }

  return p_quantity - remaining;
}

bool Book::IsResting(OrderId p_order_id) const
{
  return p_order_id < pool_size_ && pool_[p_order_id].quantity_ > Quantity{};
}

std::uint32_t Book::LevelIndex(OrderId p_order_id) const
{
  const OrderNode &node = pool_[p_order_id];
  const PriceLadder &levels = Levels(node.side_);
  const std::uint32_t index = FindLevel(levels, node.price_, node.side_);
  contract_assert(index < levels.size());
  contract_assert(levels[index].price_ == node.price_);
  return index;
}

OrderId Book::Rest(Side p_side, Price p_price, Quantity p_quantity)
{
  if (free_count_ == 0)
  {
    return kInvalidOrderId;
  }

  // One search serves both the room check and the insert.
  PriceLadder &levels = Levels(p_side);
  const std::uint32_t index = FindLevel(levels, p_price, p_side);
  return RestAtLevel(p_side, p_price, p_quantity, index);
}

OrderId Book::RestAtLevel(Side p_side, Price p_price, Quantity p_quantity, std::uint32_t p_index)
{
  PriceLadder &levels = Levels(p_side);
  const bool level_exists = p_index < levels.size() && levels[p_index].price_ == p_price;
  if (!level_exists && levels.size() >= static_cast<std::size_t>(max_price_levels_))
  {
    return kInvalidOrderId;
  }

  --free_count_;
  const OrderId order_id = free_ids_[free_count_];
  contract_assert(order_id < pool_size_);

  OrderNode &node = pool_[order_id];
  contract_assert(node.quantity_ == Quantity{});
  node.price_ = p_price;
  node.quantity_ = p_quantity;
  node.side_ = p_side;
  // Construction and ReleaseSlot clear the links of a free slot.
  contract_assert(node.prev_ == kInvalidOrderId);
  contract_assert(node.next_ == kInvalidOrderId);

  if (level_exists)
  {
    AppendToLevel(pool_.get(), pool_size_, levels[p_index], order_id, p_quantity);
    return order_id;
  }

  contract_assert(levels.size() < levels.Capacity());
  PriceLevel level;
  level.price_ = p_price;
  level.head_ = order_id;
  level.tail_ = order_id;
  level.order_count_ = 1;
  level.total_qty_ = p_quantity.units_;
  levels.Insert(p_index, level);
  return order_id;
}

PriceLadder &Book::Levels(Side p_side) { return IsBuy(p_side) ? bids_ : asks_; }

const PriceLadder &Book::Levels(Side p_side) const { return IsBuy(p_side) ? bids_ : asks_; }

} // namespace mex
