#pragma once

#include "gateway.hpp"

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <linux/time_types.h>
#include <span>
#include <type_traits>
#include <utility>

namespace mex::md_proto
{

// C++26 std::execution-shaped concepts over io_uring (no exceptions, no heap).
// Every Receiver handles all three P2300 completion channels:
//   SetValue(...)  - normal completion
//   SetError(int)  - POSIX errno
//   SetStopped()   - structured cancellation (-ECANCELED)
template <typename TReceiver, typename TValue>
concept ValueReceiver = requires(TReceiver &p_rcvr, TValue p_val, int p_err) {
  { p_rcvr.SetValue(std::move(p_val)) } noexcept;
  { p_rcvr.SetError(p_err) } noexcept;
  { p_rcvr.SetStopped() } noexcept;
};

template <typename TReceiver>
concept VoidReceiver = requires(TReceiver &p_rcvr, int p_err) {
  { p_rcvr.SetValue() } noexcept;
  { p_rcvr.SetError(p_err) } noexcept;
  { p_rcvr.SetStopped() } noexcept;
};

template <typename TOp>
concept OperationState = (!std::movable<TOp>) && (!std::copyable<TOp>) && requires(TOp &p_op) {
  { p_op.Start() } noexcept;
};

// Immovable base for every io_uring-backed OperationState.
// Its address is passed directly as sqe->user_data: zero heap allocations,
// zero virtual dispatch, and zero bit-packed slot/generation routing.
struct IoOpBase
{
  using CompleteFn = void (*)(IoOpBase *p_op, std::int32_t p_res) noexcept;

  IoOpBase() = default;
  IoOpBase(const IoOpBase &) = delete;
  IoOpBase &operator=(const IoOpBase &) = delete;
  IoOpBase(IoOpBase &&) = delete;
  IoOpBase &operator=(IoOpBase &&) = delete;

  CompleteFn complete_ = nullptr;
  bool active_ = false;
};

// Constructs an immovable OperationState directly inside std::optional::emplace
// via guaranteed copy elision (the standard P2300 emplace_from idiom).
template <typename TFactory> struct EmplaceFrom
{
  TFactory factory_;

  operator decltype(factory_())() && noexcept { return factory_(); }
};

template <typename TFactory> EmplaceFrom(TFactory) -> EmplaceFrom<TFactory>;

// Single-threaded io_uring execution context (Scheduler).
// Create() opens the ring disabled so Enable() binds SINGLE_ISSUER to the
// thread that runs the event loop.
class IoUringScheduler final
{
public:
  // clang-format off
  [[nodiscard]] static std::expected<IoUringScheduler, int> Create(std::uint32_t p_sq_entries,
                                                                   std::uint32_t p_cq_entries)
    pre(p_sq_entries >= 16)
    pre(p_cq_entries >= p_sq_entries);
  // clang-format on

  IoUringScheduler(const IoUringScheduler &) = delete;
  IoUringScheduler &operator=(const IoUringScheduler &) = delete;
  IoUringScheduler(IoUringScheduler &&) noexcept = default;
  IoUringScheduler &operator=(IoUringScheduler &&) noexcept = default;

  // Binds the ring to the calling thread. Call once before PollOnce().
  [[nodiscard]] std::expected<void, int> Enable() noexcept;

  // Low-level submission primitives used by OperationStates.
  void SubmitAccept(int p_listen_fd, IoOpBase &p_op) noexcept;
  void SubmitSend(int p_fd, std::span<const std::byte> p_bytes, IoOpBase &p_op) noexcept;
  void SubmitTimeout(__kernel_timespec &p_timespec, IoOpBase &p_op) noexcept;
  void Cancel(IoOpBase &p_op) noexcept;

  // Submits pending SQEs, waits up to p_wait_ms for completions, and dispatches
  // up to kCqeBatchMax completed operations. Returns number of CQEs dispatched.
  std::size_t PollOnce(std::chrono::milliseconds p_wait_ms) noexcept;

  // Submits any queued SQEs and dispatches already-ready CQEs without blocking.
  std::size_t PollNonBlocking() noexcept;

  [[nodiscard]] std::size_t InFlightCount() const noexcept { return in_flight_; }

private:
  explicit IoUringScheduler(UniqueRing p_ring) noexcept : ring_{std::move(p_ring)} {}

  std::size_t DrainCompletions() noexcept;

  UniqueRing ring_{};
  std::size_t in_flight_ = 0;
};

// --- Async Accept Sender / OperationState ---

template <ValueReceiver<UniqueFd> TReceiver> class AcceptOp final : public IoOpBase
{
public:
  AcceptOp(IoUringScheduler &p_sched, int p_listen_fd, TReceiver p_rcvr) noexcept
      : sched_{&p_sched}, listen_fd_{p_listen_fd}, receiver_{std::move(p_rcvr)}
  {
    complete_ = &OnComplete;
  }

  void Start() noexcept { sched_->SubmitAccept(listen_fd_, *this); }
  void RequestCancel() noexcept { sched_->Cancel(*this); }

private:
  static void OnComplete(IoOpBase *p_base, std::int32_t p_res) noexcept
  {
    auto *self = static_cast<AcceptOp *>(p_base);
    if (p_res == -ECANCELED)
    {
      self->receiver_.SetStopped();
      return;
    }
    if (p_res < 0)
    {
      self->receiver_.SetError(-p_res);
      return;
    }
    self->receiver_.SetValue(UniqueFd{p_res});
  }

  IoUringScheduler *sched_ = nullptr;
  int listen_fd_ = -1;
  TReceiver receiver_;
};

struct AcceptSender
{
  IoUringScheduler *sched_ = nullptr;
  int listen_fd_ = -1;

  template <ValueReceiver<UniqueFd> TReceiver>
  [[nodiscard]] auto Connect(TReceiver p_rcvr) const noexcept -> AcceptOp<TReceiver>
  {
    return AcceptOp<TReceiver>{*sched_, listen_fd_, std::move(p_rcvr)};
  }
};

// --- Async Send Sender / OperationState ---

template <ValueReceiver<std::size_t> TReceiver> class SendOp final : public IoOpBase
{
public:
  SendOp(IoUringScheduler &p_sched, int p_fd, std::span<const std::byte> p_bytes,
         TReceiver p_rcvr) noexcept
      : sched_{&p_sched}, fd_{p_fd}, bytes_{p_bytes}, receiver_{std::move(p_rcvr)}
  {
    complete_ = &OnComplete;
  }

  void Start() noexcept { sched_->SubmitSend(fd_, bytes_, *this); }
  void RequestCancel() noexcept { sched_->Cancel(*this); }

private:
  static void OnComplete(IoOpBase *p_base, std::int32_t p_res) noexcept
  {
    auto *self = static_cast<SendOp *>(p_base);
    if (p_res == -ECANCELED)
    {
      self->receiver_.SetStopped();
      return;
    }
    if (p_res < 0)
    {
      self->receiver_.SetError(-p_res);
      return;
    }
    self->receiver_.SetValue(static_cast<std::size_t>(p_res));
  }

  IoUringScheduler *sched_ = nullptr;
  int fd_ = -1;
  std::span<const std::byte> bytes_{};
  TReceiver receiver_;
};

struct SendSender
{
  IoUringScheduler *sched_ = nullptr;
  int fd_ = -1;
  std::span<const std::byte> bytes_{};

  template <ValueReceiver<std::size_t> TReceiver>
  [[nodiscard]] auto Connect(TReceiver p_rcvr) const noexcept -> SendOp<TReceiver>
  {
    return SendOp<TReceiver>{*sched_, fd_, bytes_, std::move(p_rcvr)};
  }
};

// --- Async Timeout Sender / OperationState ---

template <VoidReceiver TReceiver> class TimeoutOp final : public IoOpBase
{
public:
  TimeoutOp(IoUringScheduler &p_sched, std::chrono::nanoseconds p_delay, TReceiver p_rcvr) noexcept
      : sched_{&p_sched}, ts_{.tv_sec = p_delay.count() / 1'000'000'000LL,
                              .tv_nsec = p_delay.count() % 1'000'000'000LL},
        receiver_{std::move(p_rcvr)}
  {
    complete_ = &OnComplete;
  }

  void Start() noexcept { sched_->SubmitTimeout(ts_, *this); }
  void RequestCancel() noexcept { sched_->Cancel(*this); }

private:
  static void OnComplete(IoOpBase *p_base, std::int32_t p_res) noexcept
  {
    auto *self = static_cast<TimeoutOp *>(p_base);
    if (p_res == -ECANCELED)
    {
      self->receiver_.SetStopped();
      return;
    }
    // io_uring_prep_timeout completes with -ETIME when the timer expires normally.
    if (p_res == -ETIME || p_res == 0)
    {
      self->receiver_.SetValue();
      return;
    }
    self->receiver_.SetError(-p_res);
  }

  IoUringScheduler *sched_ = nullptr;
  __kernel_timespec ts_{};
  TReceiver receiver_;
};

struct TimeoutSender
{
  IoUringScheduler *sched_ = nullptr;
  std::chrono::nanoseconds delay_{};

  template <VoidReceiver TReceiver>
  [[nodiscard]] auto Connect(TReceiver p_rcvr) const noexcept -> TimeoutOp<TReceiver>
  {
    return TimeoutOp<TReceiver>{*sched_, delay_, std::move(p_rcvr)};
  }
};

} // namespace mex::md_proto
