#pragma once

// Two values at a time, written once: the batch types, a few primitives, one reduction loop, and the reductions that skip absent values (any NaN) for the statistics in `analytics`.
// `simd_detail` is not public API.
//
// A batch is two `Scalar`s.
// `VectorBatch` is a 16-byte GCC/Clang vector extension, one NEON or SSE2 register, so it needs no compiler flag; `PortableBatch` is a struct of two `Scalar`s in standard C++.
// `ATL_SIMD_VECTOR` (internal) is 1 where vector extensions are available (GCC, Clang, Apple Clang, clang-cl, Intel oneAPI) and 0 elsewhere (MSVC, Intel classic, NVHPC); `Batch` is the vector form where it is 1 and the struct form elsewhere.
// Both forms are compiled where both exist, so a test can compare them.
// The primitives follow `std::simd` in shape (operators, a mask from a comparison, `select`, `reduce` for the lane sum); only the overloads the reductions call are defined.
//
// Each computation is a generic lambda that takes the running sum and a value and returns the sum plus its term, called with batches in the loop's body and with `Scalar`s in its tail.
// Adding the term inside the lambda keeps the squared deviation's multiplication and addition in one expression, which a compiler may fuse.
// Both forms perform the same operations in the same order.
// The count is exact, and the sum adds in that fixed order.
// The sum contains no multiplication, so a numeric (non-NaN) sum has the same bits in either form and on every compiler whose additions round to binary64 under the same rounding and subnormal modes, without reassociation.
// A NaN the arithmetic produces (opposite infinities, or partial sums that overflow) is guaranteed only to be a NaN: its sign and payload depend on the architecture (0x7ff8... on arm64, 0xfff8... with x86 SSE2).
// The squared deviation has the same order too, but a compiler may fuse its multiplication into the addition in one form and not in the other, so its last bits can differ.
//
// Every reduction takes a `SeriesView`, which holds a valid pointer and length; only `load` takes an address.
// The loop reads through the view's `data()`, not its checked `operator[]`, so a debug build checks no element.

#include "./matrix.hpp"
#include "./scalar.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

// Nested: `#if defined(__has_attribute) && __has_attribute(...)` fails to preprocess where the probe is absent.
#if defined(__has_attribute)
#if __has_attribute(vector_size) && (defined(__clang__) || defined(__GNUC__)) && !defined(__INTEL_COMPILER) && \
  !defined(__NVCOMPILER) && !defined(__PGI)
#define ATL_SIMD_VECTOR 1
#endif
#endif
#ifndef ATL_SIMD_VECTOR
#define ATL_SIMD_VECTOR 0
#endif

namespace algotradelib {
namespace math {
namespace simd_detail {

static_assert(sizeof(Scalar) == 8, "a batch holds two 8-byte values in 16 bytes");

// Two values as a plain struct, for compilers without vector extensions.
struct PortableBatch {
  Scalar lane_[2];
};

// Which lanes of a `PortableBatch` comparison hold.
struct PortableMask {
  bool lane_[2];
};

static_assert(sizeof(PortableBatch) == 2 * sizeof(Scalar), "a portable batch has no padding");
static_assert(std::is_trivially_copyable<PortableBatch>::value, "a portable batch is copied by memcpy");

#if ATL_SIMD_VECTOR

// Two values in one 16-byte vector; a comparison gives a mask of the same size, all ones where it holds.
typedef Scalar VectorBatch __attribute__((vector_size(16)));
using VectorMask = decltype(VectorBatch{} == VectorBatch{});
static_assert(sizeof(VectorBatch) == 2 * sizeof(Scalar), "a vector batch holds two values");
static_assert(sizeof(VectorMask) == sizeof(VectorBatch), "a comparison mask has the size of the vector it compares");

using Batch = VectorBatch;

#else

using Batch = PortableBatch;

#endif

// How many values a batch holds.
template <class B>
inline constexpr Index lanes_v = static_cast<Index>(sizeof(B) / sizeof(Scalar));

// Copies `lanes_v<B>` values from `data` into a batch: no alignment needed, and no access through a vector type aliases the input.
template <class B>
B load(const Scalar* data);

template <>
inline PortableBatch load<PortableBatch>(const Scalar* data) {
  PortableBatch x;
  std::memcpy(x.lane_, data, sizeof x.lane_);
  return x;
}

// `value` in every lane.
template <class B>
B broadcast(Scalar value);

template <>
inline Scalar broadcast<Scalar>(Scalar value) {
  return value;
}

template <>
inline PortableBatch broadcast<PortableBatch>(Scalar value) {
  return PortableBatch{{value, value}};
}

inline PortableBatch operator+(PortableBatch a, PortableBatch b) {
  return PortableBatch{{a.lane_[0] + b.lane_[0], a.lane_[1] + b.lane_[1]}};
}

inline PortableBatch operator-(PortableBatch a, Scalar b) {
  return PortableBatch{{a.lane_[0] - b, a.lane_[1] - b}};
}

inline PortableBatch operator*(PortableBatch a, PortableBatch b) {
  return PortableBatch{{a.lane_[0] * b.lane_[0], a.lane_[1] * b.lane_[1]}};
}

inline PortableMask operator==(PortableBatch a, PortableBatch b) {
  return PortableMask{{a.lane_[0] == b.lane_[0], a.lane_[1] == b.lane_[1]}};
}

// `a` where `mask` holds, `b` elsewhere, lane by lane; a selection copies a value exactly.
inline Scalar select(bool mask, Scalar a, Scalar b) {
  return mask ? a : b;
}

inline PortableBatch select(PortableMask mask, PortableBatch a, PortableBatch b) {
  return PortableBatch{{mask.lane_[0] ? a.lane_[0] : b.lane_[0], mask.lane_[1] ? a.lane_[1] : b.lane_[1]}};
}

// The sum of the lanes.
inline Scalar reduce(PortableBatch x) {
  return x.lane_[0] + x.lane_[1];
}

#if ATL_SIMD_VECTOR

template <>
inline VectorBatch load<VectorBatch>(const Scalar* data) {
  VectorBatch x;
  std::memcpy(&x, data, sizeof x);
  return x;
}

template <>
inline VectorBatch broadcast<VectorBatch>(Scalar value) {
  return VectorBatch{value, value};
}

// Bit by bit, through equal-width casts, which reinterpret and do not convert.
inline VectorBatch select(VectorMask mask, VectorBatch a, VectorBatch b) {
  return (VectorBatch)((mask & (VectorMask)a) | (~mask & (VectorMask)b));
}

inline Scalar reduce(VectorBatch x) {
  return x[0] + x[1];
}

#endif

// `value` where `x` is observed, zero where it is absent (any NaN).
template <class T>
T keep_present(T x, T value) {
  return select(x == x, value, broadcast<T>(0));
}

// The sum of the terms `op` adds over `values`, where `op(acc, x)` returns `acc` plus the term of `x`: four batch accumulators, combined as `(s0 + s1) + (s2 + s3)`, then the lane sum, then the remaining values in order through the same `op` on `Scalar`s.
template <class B, class Op>
Scalar sum_of(SeriesView values, Op op) {
  constexpr Index lanes = lanes_v<B>;
  constexpr Index step = 4 * lanes;
  const Scalar* data = values.data();
  B s0 = broadcast<B>(0);
  B s1 = broadcast<B>(0);
  B s2 = broadcast<B>(0);
  B s3 = broadcast<B>(0);
  Index i = 0;
  for (; values.size() - i >= step; i += step) {
    s0 = op(s0, load<B>(data + i));
    s1 = op(s1, load<B>(data + i + lanes));
    s2 = op(s2, load<B>(data + i + 2 * lanes));
    s3 = op(s3, load<B>(data + i + 3 * lanes));
  }
  Scalar total = reduce((s0 + s1) + (s2 + s3));
  for (; i < values.size(); ++i) {
    total = op(total, data[i]);
  }
  return total;
}

// The most values one count adds in floating point: every partial count up to 2^53 is exact.
// 2^52 is formed in 64 bits and capped at `Index`'s maximum, so where `Index` has 32 bits every view is one segment.
inline constexpr Index count_chunk =
  static_cast<Index>((std::min)(std::int64_t{1} << 52, static_cast<std::int64_t>((std::numeric_limits<Index>::max)())));

// How many of `values` are observed, counted in segments of at most `chunk` values (`0 < chunk <= count_chunk`), each converted to an integer before it is added.
template <class B = Batch>
Index count_observed(SeriesView values, Index chunk = count_chunk) {
  const auto one = [](auto acc, auto x) {
    return acc + keep_present(x, broadcast<decltype(x)>(1));
  };
  Index count = 0;
  Index start = 0;
  for (; values.size() - start > chunk; start += chunk) {
    count += static_cast<Index>(sum_of<B>(values.segment(start, chunk), one));
  }
  return count + static_cast<Index>(sum_of<B>(values.segment(start, values.size() - start), one));
}

// The sum of the observed `values`.
template <class B = Batch>
Scalar sum_observed(SeriesView values) {
  return sum_of<B>(values, [](auto acc, auto x) {
    return acc + keep_present(x, x);
  });
}

// The sum of `(x - mean)^2` over the observed `x` in `values`.
// An absent value's deviation is zeroed before it is squared, so it adds exactly zero even when `mean` is not finite.
template <class B = Batch>
Scalar squared_deviation(SeriesView values, Scalar mean) {
  return sum_of<B>(values, [mean](auto acc, auto x) {
    const auto deviation = keep_present(x, x - mean);
    return acc + deviation * deviation;
  });
}

} // namespace simd_detail
} // namespace math
} // namespace algotradelib
