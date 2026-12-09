#include "md_exec.hpp"

#include <array>
#include <cerrno>
#include <liburing.h>
#include <sys/socket.h>

namespace mex::md_proto
{
namespace
{

// Upper bound on CQEs dispatched per PollOnce call (TigerStyle loop limit).
constexpr std::size_t kCqeBatchMax = 128;

// Tuned for a single-threaded event loop: kernel defers task work until we peek.
constexpr std::uint32_t kRingFlags =
    IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_R_DISABLED | IORING_SETUP_COOP_TASKRUN |
    IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_CQSIZE | IORING_SETUP_CLAMP;

[[nodiscard]] io_uring_sqe *AcquireSqe(io_uring *p_ring) noexcept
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

} // namespace

std::expected<IoUringScheduler, int> IoUringScheduler::Create(std::uint32_t p_sq_entries,
                                                              std::uint32_t p_cq_entries)
{
  auto ring = UniqueRing::Create(p_sq_entries, p_cq_entries, kRingFlags);
  if (!ring.has_value())
  {
    return std::unexpected(ring.error());
  }
  return IoUringScheduler{std::move(*ring)};
}

std::expected<void, int> IoUringScheduler::Enable() noexcept
{
  const int result = io_uring_enable_rings(ring_.Get());
  if (result < 0)
  {
    return std::unexpected(-result);
  }
  return {};
}

void IoUringScheduler::SubmitAccept(int p_listen_fd, IoOpBase &p_op) noexcept
{
  contract_assert(!p_op.active_);
  contract_assert(p_op.complete_ != nullptr);
  io_uring_sqe *sqe = AcquireSqe(ring_.Get());
  io_uring_prep_accept(sqe, p_listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
  io_uring_sqe_set_data(sqe, &p_op);
  p_op.active_ = true;
  ++in_flight_;
}

void IoUringScheduler::SubmitSend(int p_fd, std::span<const std::byte> p_bytes,
                                  IoOpBase &p_op) noexcept
{
  contract_assert(!p_op.active_);
  contract_assert(p_op.complete_ != nullptr);
  contract_assert(!p_bytes.empty());
  io_uring_sqe *sqe = AcquireSqe(ring_.Get());
  io_uring_prep_send(sqe, p_fd, p_bytes.data(), p_bytes.size(), MSG_NOSIGNAL);
  io_uring_sqe_set_data(sqe, &p_op);
  p_op.active_ = true;
  ++in_flight_;
}

void IoUringScheduler::SubmitTimeout(__kernel_timespec &p_timespec, IoOpBase &p_op) noexcept
{
  contract_assert(!p_op.active_);
  contract_assert(p_op.complete_ != nullptr);
  io_uring_sqe *sqe = AcquireSqe(ring_.Get());
  io_uring_prep_timeout(sqe, &p_timespec, 0, 0);
  io_uring_sqe_set_data(sqe, &p_op);
  p_op.active_ = true;
  ++in_flight_;
}

void IoUringScheduler::Cancel(IoOpBase &p_op) noexcept
{
  if (!p_op.active_)
  {
    return;
  }
  // Cancel completions carry nullptr user_data so DrainCompletions ignores them.
  // The original op still completes (either normally or with -ECANCELED).
  io_uring_sqe *sqe = AcquireSqe(ring_.Get());
  io_uring_prep_cancel(sqe, &p_op, 0);
  io_uring_sqe_set_data(sqe, nullptr);
}

std::size_t IoUringScheduler::DrainCompletions() noexcept
{
  std::array<io_uring_cqe *, kCqeBatchMax> batch{};
  const unsigned ready = io_uring_peek_batch_cqe(ring_.Get(), batch.data(), kCqeBatchMax);
  if (ready == 0)
  {
    return 0;
  }
  // Copy (op, res) before advancing CQ so callbacks can safely submit new SQEs.
  struct Completed
  {
    IoOpBase *op_ = nullptr;
    std::int32_t res_ = 0;
  };
  std::array<Completed, kCqeBatchMax> done{};
  std::size_t count = 0;
  for (unsigned index = 0; index < ready; ++index)
  {
    auto *op = static_cast<IoOpBase *>(io_uring_cqe_get_data(batch[index]));
    if (op != nullptr)
    {
      done[count++] = Completed{.op_ = op, .res_ = batch[index]->res};
    }
  }
  io_uring_cq_advance(ring_.Get(), ready);

  for (std::size_t index = 0; index < count; ++index)
  {
    IoOpBase *op = done[index].op_;
    contract_assert(op->active_);
    contract_assert(in_flight_ > 0);
    op->active_ = false;
    --in_flight_;
    op->complete_(op, done[index].res_);
  }
  return count;
}

std::size_t IoUringScheduler::PollOnce(std::chrono::milliseconds p_wait_ms) noexcept
{
  __kernel_timespec ts{
      .tv_sec = p_wait_ms.count() / 1000,
      .tv_nsec = (p_wait_ms.count() % 1000) * 1'000'000LL,
  };
  io_uring_cqe *cqe = nullptr;
  static_cast<void>(io_uring_submit_and_wait_timeout(ring_.Get(), &cqe, 1, &ts, nullptr));
  return DrainCompletions();
}

std::size_t IoUringScheduler::PollNonBlocking() noexcept
{
  static_cast<void>(io_uring_submit(ring_.Get()));
  return DrainCompletions();
}

} // namespace mex::md_proto
