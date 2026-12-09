#pragma once

// Two-lane batches, their primitives, one reduction loop, and the reductions that skip absent values (any NaN).
// `simd_detail` is not public API.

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
/** @brief 1 where GCC/Clang vector extensions are available (not Intel classic, NVHPC or PGI), 0 elsewhere. */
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

/** @brief Two values in a struct, for compilers without vector extensions. */
struct PortableBatch {
  Scalar lane_[2];
};

/** @brief Which lanes of a `PortableBatch` comparison hold. */
struct PortableMask {
  bool lane_[2];
};

static_assert(sizeof(PortableBatch) == 2 * sizeof(Scalar), "a portable batch has no padding");
static_assert(std::is_trivially_copyable<PortableBatch>::value, "a portable batch is copied by memcpy");

#if ATL_SIMD_VECTOR

/** @brief Two values in one 16-byte vector (one NEON or SSE2 register, no compiler flag). */
typedef Scalar VectorBatch __attribute__((vector_size(16)));
/** @brief A `VectorBatch` comparison: all ones in a lane where it holds, zeros elsewhere. */
using VectorMask = decltype(VectorBatch{} == VectorBatch{});
static_assert(sizeof(VectorBatch) == 2 * sizeof(Scalar), "a vector batch holds two values");
static_assert(sizeof(VectorMask) == sizeof(VectorBatch), "a comparison mask has the size of the vector it compares");

/** @brief The default batch: `VectorBatch` where `ATL_SIMD_VECTOR` is 1. */
using Batch = VectorBatch;

#else

/** @brief The default batch: `PortableBatch` where `ATL_SIMD_VECTOR` is 0. */
using Batch = PortableBatch;

#endif

/** @brief How many values a batch of type `B` holds. */
template <class B>
inline constexpr Index lanes_v = static_cast<Index>(sizeof(B) / sizeof(Scalar));

/** @brief Copies `lanes_v<B>` values from `data` into a batch: unaligned, and no access through a vector type. */
template <class B>
B load(const Scalar* data);

template <>
inline PortableBatch load<PortableBatch>(const Scalar* data) {
  PortableBatch x;
  std::memcpy(x.lane_, data, sizeof x.lane_);
  return x;
}

/** @brief A batch of type `B` (or a `Scalar`) with `value` in every lane. */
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

/** @brief Adds lane by lane. */
inline PortableBatch operator+(PortableBatch a, PortableBatch b) {
  return PortableBatch{{a.lane_[0] + b.lane_[0], a.lane_[1] + b.lane_[1]}};
}

/** @brief Subtracts `b` from every lane of `a`. */
inline PortableBatch operator-(PortableBatch a, Scalar b) {
  return PortableBatch{{a.lane_[0] - b, a.lane_[1] - b}};
}

/** @brief Multiplies lane by lane. */
inline PortableBatch operator*(PortableBatch a, PortableBatch b) {
  return PortableBatch{{a.lane_[0] * b.lane_[0], a.lane_[1] * b.lane_[1]}};
}

/** @brief Compares lane by lane. */
inline PortableMask operator==(PortableBatch a, PortableBatch b) {
  return PortableMask{{a.lane_[0] == b.lane_[0], a.lane_[1] == b.lane_[1]}};
}

/** @brief `a` where `mask` holds, `b` elsewhere; a selection copies a value exactly. */
inline Scalar select(bool mask, Scalar a, Scalar b) {
  return mask ? a : b;
}

/** @brief `a` where `mask` holds, `b` elsewhere, lane by lane. */
inline PortableBatch select(PortableMask mask, PortableBatch a, PortableBatch b) {
  return PortableBatch{{mask.lane_[0] ? a.lane_[0] : b.lane_[0], mask.lane_[1] ? a.lane_[1] : b.lane_[1]}};
}

/** @brief The sum of the lanes, lane 0 plus lane 1. */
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

/** @brief `a` where `mask` holds, `b` elsewhere, lane by lane. */
inline VectorBatch select(VectorMask mask, VectorBatch a, VectorBatch b) {
  // Bit by bit, through equal-width casts, which reinterpret and do not convert.
  return (VectorBatch)((mask & (VectorMask)a) | (~mask & (VectorMask)b));
}

/** @brief The sum of the lanes, lane 0 plus lane 1. */
inline Scalar reduce(VectorBatch x) {
  return x[0] + x[1];
}

#endif

/** @brief `value` where `x` is observed, zero where it is absent (any NaN), for a `Scalar` or a batch. */
template <class T>
T keep_present(T x, T value) {
  return select(x == x, value, broadcast<T>(0));
}

/**
 * @brief Sums the terms `op` adds over `values`, with four batch accumulators in a fixed order.
 *
 * The accumulators combine as `(s0 + s1) + (s2 + s3)`, then the lanes, then the remaining values in order.
 *
 * @tparam B The batch type.
 * @tparam Op A generic callable; `op(acc, x)` returns `acc` plus the term of `x`, for batches and for `Scalar`s.
 * @param values The values.
 * @param op The term.
 * @return The sum.
 */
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

// 2^52 keeps every partial count below 2^53, where doubles are exact; it is formed in 64 bits before the cap.
/** @brief The longest segment one count sums in floating point: 2^52, or `Index`'s maximum where that is smaller. */
inline constexpr Index count_chunk =
  static_cast<Index>((std::min)(std::int64_t{1} << 52, static_cast<std::int64_t>((std::numeric_limits<Index>::max)())));

/**
 * @brief Counts the observed `values`; the count is exact and integral.
 *
 * Each segment of at most `chunk` values is converted to `Index` before it is added.
 *
 * @tparam B The batch type.
 * @param values The values.
 * @param chunk The longest segment (`0 < chunk <= count_chunk`).
 * @return How many values are not NaN.
 */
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

/**
 * @brief Sums the observed `values`.
 *
 * A non-NaN sum has the same bits in either batch form and on any compiler whose additions round to binary64 without reassociation.
 * A NaN result is only guaranteed to be a NaN.
 *
 * @tparam B The batch type.
 * @param values The values; NaN entries are skipped.
 * @return The sum.
 */
template <class B = Batch>
Scalar sum_observed(SeriesView values) {
  return sum_of<B>(values, [](auto acc, auto x) {
    return acc + keep_present(x, x);
  });
}

/**
 * @brief Sums `(x - mean)^2` over the observed `x` in `values`.
 *
 * An absent value adds exactly zero, even when `mean` is not finite.
 * The last bits can differ where a compiler fuses the multiply and the add.
 *
 * @tparam B The batch type.
 * @param values The values; NaN entries are skipped.
 * @param mean The value the deviations are taken from.
 * @return The sum of squared deviations.
 */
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
