#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <sys/mman.h>
#include <type_traits>
#include <unistd.h>
#include <utility>

namespace mex
{

// Advises transparent huge pages on complete interior OS pages of a large buffer.
inline void AdviseHugePages(void *p_data, std::size_t p_bytes)
{
  constexpr std::size_t kHugePageMinBytes = 2 * 1024 * 1024;
  if (p_data == nullptr || p_bytes < kHugePageMinBytes)
  {
    return;
  }
  const long page_size = ::sysconf(_SC_PAGESIZE);
  if (page_size <= 0)
  {
    return;
  }
  const auto page = static_cast<std::uintptr_t>(page_size);
  const auto raw = reinterpret_cast<std::uintptr_t>(p_data);
  const std::uintptr_t start = (raw + page - 1) & ~(page - 1);
  const std::uintptr_t end = (raw + p_bytes) & ~(page - 1);
  if (end > start)
  {
    static_cast<void>(::madvise(reinterpret_cast<void *>(start), end - start, MADV_HUGEPAGE));
  }
}

// Fixed-capacity uninitialized storage for trivially destructible types.
// Allocates once at construction without touching or zero-faulting unused pages.
template <typename T, std::size_t Alignment = alignof(T)>
  requires std::is_trivially_destructible_v<T>
class RawArray final
{
public:
  RawArray() = default;
  explicit RawArray(std::size_t p_count)
      pre(p_count <= std::numeric_limits<std::size_t>::max() / sizeof(T))
      : data_(Allocate(p_count))
  {
  }
  ~RawArray() { Deallocate(); }
  RawArray(const RawArray &) = delete;
  RawArray &operator=(const RawArray &) = delete;
  RawArray(RawArray &&p_other) noexcept : data_(std::exchange(p_other.data_, nullptr)) {}
  RawArray &operator=(RawArray &&p_other) noexcept
  {
    if (this != &p_other)
    {
      Deallocate();
      data_ = std::exchange(p_other.data_, nullptr);
    }
    return *this;
  }

  [[nodiscard]] T *get() { return data_; }
  [[nodiscard]] const T *get() const { return data_; }
  [[nodiscard]] T &operator[](std::size_t p_index) { return data_[p_index]; }
  [[nodiscard]] const T &operator[](std::size_t p_index) const { return data_[p_index]; }

private:
  static constexpr std::size_t kAlign = std::max(alignof(T), Alignment);

  static T *Allocate(std::size_t p_count)
  {
    if (p_count == 0)
    {
      return nullptr;
    }
    const std::size_t bytes = p_count * sizeof(T);
    if constexpr (kAlign > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
    {
      return static_cast<T *>(::operator new(bytes, std::align_val_t{kAlign}));
    }
    return static_cast<T *>(::operator new(bytes));
  }

  void Deallocate()
  {
    if (data_ != nullptr)
    {
      if constexpr (kAlign > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
      {
        ::operator delete(data_, std::align_val_t{kAlign});
      }
      else
      {
        ::operator delete(data_);
      }
      data_ = nullptr;
    }
  }

  T *data_ = nullptr;
};

} // namespace mex
