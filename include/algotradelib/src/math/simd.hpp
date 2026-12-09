#pragma once

/**
 * @file
 * @brief Batches of two `Scalar`s: element-wise loops and reductions over a `SeriesView` that skip absent values (any NaN), and `SeriesView - Scalar`.
 */

#include "./matrix.hpp"
#include "./scalar.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>

// `ATL_SIMD_VECTOR` (internal) is 1 where GCC/Clang vector extensions are available, 0 elsewhere; users write `simd::Batch`.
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
namespace simd {

static_assert(sizeof(Scalar) == 8, "a batch holds two 8-byte values in 16 bytes");

/** @cond */

// Two values in a struct, for compilers without vector extensions.
struct PortableBatch {
  Scalar lane_[2];
};

struct PortableMask {
  bool lane_[2];
};

static_assert(sizeof(PortableBatch) == 2 * sizeof(Scalar), "a portable batch has no padding");

#if ATL_SIMD_VECTOR

// Two values in one 16-byte NEON or SSE2 register.
typedef Scalar VectorBatch __attribute__((vector_size(16)));
// All ones in a lane where a comparison holds, zeros elsewhere.
using VectorMask = decltype(VectorBatch{} == VectorBatch{});
static_assert(sizeof(VectorBatch) == 2 * sizeof(Scalar), "a vector batch holds two values");
static_assert(sizeof(VectorMask) == sizeof(VectorBatch), "a comparison mask has the size of the vector it compares");

#endif

template <class B>
inline constexpr Index lanes_v = static_cast<Index>(sizeof(B) / sizeof(Scalar));

// `load` and `store` copy `lanes_v<B>` values; `data` needs only `Scalar` alignment.
template <class B>
B load(const Scalar* data);

template <>
inline PortableBatch load<PortableBatch>(const Scalar* data) {
  PortableBatch x;
  std::memcpy(x.lane_, data, sizeof x.lane_);
  return x;
}

inline void store(PortableBatch x, Scalar* data) {
  std::memcpy(data, x.lane_, sizeof x.lane_);
}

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

// `a` where `mask` holds, `b` elsewhere, copied exactly.
inline Scalar select(bool mask, Scalar a, Scalar b) {
  return mask ? a : b;
}

inline PortableBatch select(PortableMask mask, PortableBatch a, PortableBatch b) {
  return PortableBatch{{mask.lane_[0] ? a.lane_[0] : b.lane_[0], mask.lane_[1] ? a.lane_[1] : b.lane_[1]}};
}

// Lane 0 plus lane 1.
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

inline void store(VectorBatch x, Scalar* data) {
  std::memcpy(data, &x, sizeof x);
}

template <>
inline VectorBatch broadcast<VectorBatch>(Scalar value) {
  return VectorBatch{value, value};
}

// Bit by bit, through equal-width casts; each lane of `mask` is all ones or all zeros, as a comparison gives.
inline VectorBatch select(VectorMask mask, VectorBatch a, VectorBatch b) {
  return (VectorBatch)((mask & (VectorMask)a) | (~mask & (VectorMask)b));
}

inline Scalar reduce(VectorBatch x) {
  return x[0] + x[1];
}

#endif

// `value` where `x` is observed, zero where `x` is absent (any NaN).
template <class T>
T keep_present(T x, T value) {
  return select(x == x, value, broadcast<T>(0));
}

/** @endcond */

/**
 * @typedef Batch
 * @brief The batch the loops use by default: two values in one vector register where GCC/Clang vector extensions are available, in a struct elsewhere.
 */
#if ATL_SIMD_VECTOR
using Batch = VectorBatch;
#else
using Batch = PortableBatch;
#endif

/**
 * @brief Sums the terms `op` adds over `values` in a fixed order: four batch accumulators combined as `(s0 + s1) + (s2 + s3)`, then the lanes, then the remaining values.
 * @tparam B The batch type.
 * @tparam Op A generic callable; `op(acc, x)` returns `acc` plus the term of `x`, for batches and for `Scalar`s.
 * @param values The values.
 * @param op The term; one that uses only the primitives in this namespace compiles with both batch forms.
 * @return The sum.
 */
template <class B = Batch, class Op>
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

/** @brief The longest segment one count sums in floating point: 2^52, so every partial count is exact, or `Index`'s maximum where that is smaller. */
inline constexpr Index count_chunk =
  static_cast<Index>((std::min)(std::int64_t{1} << 52, static_cast<std::int64_t>((std::numeric_limits<Index>::max)())));

/**
 * @brief Counts the observed `values`; the count is exact and integral.
 * @pre `0 < chunk <= count_chunk`.
 * @tparam B The batch type.
 * @param values The values.
 * @param chunk The longest segment counted in floating point before it is converted to `Index`.
 * @return How many values are not NaN.
 */
template <class B = Batch>
Index count_observed(SeriesView values, Index chunk = count_chunk) {
  ATL_ASSERT(0 < chunk && chunk <= count_chunk);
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
 * The additions run in `sum_of`'s fixed order, so a non-NaN sum has the same bits in either batch form and on any compiler that rounds to binary64 under the same rounding and subnormal modes, does not reassociate, and honours NaN comparisons (not `-ffinite-math-only`).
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
 * @brief Writes `op(x)` for each `x` in `values` to `out`, a batch at a time, then the remaining values one by one.
 * @tparam B The batch type.
 * @tparam Op A generic callable; `op(x)` returns the result for a batch and for a `Scalar`.
 * @param values The values.
 * @param out The first of `values.size()` writable values; `Scalar` alignment suffices.
 * @param op The function.
 * @pre `out` is `values.data()` or does not overlap `values`.
 */
template <class B = Batch, class Op>
void transform(SeriesView values, Scalar* out, Op op) {
  constexpr Index lanes = lanes_v<B>;
  const Scalar* data = values.data();
  Index i = 0;
  for (; values.size() - i >= lanes; i += lanes) {
    store(op(load<B>(data + i)), out + i);
  }
  for (; i < values.size(); ++i) {
    out[i] = op(data[i]);
  }
}

/**
 * @brief Sums `x * x` over the observed `x` in `values`; for squared deviations, pass `values - mean`.
 *
 * Where a compiler fuses the multiply and the add, the rounding can differ, and so can whether the sum overflows.
 *
 * @tparam B The batch type.
 * @param values The values; NaN entries are skipped.
 * @return The sum of squares.
 */
template <class B = Batch>
Scalar sum_of_squares(SeriesView values) {
  return sum_of<B>(values, [](auto acc, auto x) {
    const auto k = keep_present(x, x);
    return acc + k * k;
  });
}

} // namespace simd

/**
 * @brief Subtracts `value` from each entry of `values`.
 * @param values The values.
 * @param value The value subtracted.
 * @return The differences; a NaN entry stays NaN.
 * @throws std::bad_alloc If the allocation fails.
 */
inline Vector operator-(SeriesView values, Scalar value) {
  Vector result(values.size());
  simd::transform(values, result.data(), [value](auto x) {
    return x - value;
  });
  return result;
}

} // namespace math
} // namespace algotradelib
