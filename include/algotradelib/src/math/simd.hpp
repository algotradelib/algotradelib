#pragma once

/**
 * @file
 * @brief Two-lane batches of `Scalar`s, their primitives, and the reductions over a `SeriesView` that skip absent values (any NaN).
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

/** @brief Two values in a struct, for compilers without vector extensions. */
struct PortableBatch {
  /** @brief The values, lane 0 first. */
  Scalar lane_[2];
};

/** @brief Which lanes of a `PortableBatch` comparison hold. */
struct PortableMask {
  /** @brief Whether each lane holds, lane 0 first. */
  bool lane_[2];
};

static_assert(sizeof(PortableBatch) == 2 * sizeof(Scalar), "a portable batch has no padding");

/**
 * @typedef Batch
 * @brief The batch the reductions use by default: `VectorBatch` where GCC/Clang vector extensions are available, `PortableBatch` elsewhere.
 */
#if ATL_SIMD_VECTOR

/** @brief Two values in one 16-byte vector: one NEON or SSE2 register on arm64 and x86-64. */
typedef Scalar VectorBatch __attribute__((vector_size(16)));
/** @brief A `VectorBatch` comparison: all ones in a lane where it holds, zeros elsewhere. */
using VectorMask = decltype(VectorBatch{} == VectorBatch{});
static_assert(sizeof(VectorBatch) == 2 * sizeof(Scalar), "a vector batch holds two values");
static_assert(sizeof(VectorMask) == sizeof(VectorBatch), "a comparison mask has the size of the vector it compares");

using Batch = VectorBatch;

#else

using Batch = PortableBatch;

#endif

/** @brief How many values a batch of type `B` holds. */
template <class B>
inline constexpr Index lanes_v = static_cast<Index>(sizeof(B) / sizeof(Scalar));

/**
 * @brief Copies `lanes_v<B>` values into a batch.
 * @tparam B The batch type.
 * @param data The first of at least `lanes_v<B>` readable values; `Scalar` alignment suffices.
 * @return The batch.
 */
template <class B>
B load(const Scalar* data);

/** @copydoc load */
template <>
inline PortableBatch load<PortableBatch>(const Scalar* data) {
  PortableBatch x;
  std::memcpy(x.lane_, data, sizeof x.lane_);
  return x;
}

/**
 * @brief Copies the lanes of `x` to `data`.
 * @param x The batch.
 * @param data The first of at least `lanes_v` writable values; `Scalar` alignment suffices.
 */
inline void store(PortableBatch x, Scalar* data) {
  std::memcpy(data, x.lane_, sizeof x.lane_);
}

/**
 * @brief Puts `value` in every lane of a batch.
 * @tparam B The batch type, or `Scalar`.
 * @param value The value.
 * @return The batch.
 */
template <class B>
B broadcast(Scalar value);

/** @copydoc broadcast */
template <>
inline Scalar broadcast<Scalar>(Scalar value) {
  return value;
}

/** @copydoc broadcast */
template <>
inline PortableBatch broadcast<PortableBatch>(Scalar value) {
  return PortableBatch{{value, value}};
}

/**
 * @brief Adds lane by lane.
 * @param a The first batch.
 * @param b The second batch.
 * @return The sums.
 */
inline PortableBatch operator+(PortableBatch a, PortableBatch b) {
  return PortableBatch{{a.lane_[0] + b.lane_[0], a.lane_[1] + b.lane_[1]}};
}

/**
 * @brief Subtracts `b` from every lane of `a`.
 * @param a The batch.
 * @param b The value.
 * @return The differences.
 */
inline PortableBatch operator-(PortableBatch a, Scalar b) {
  return PortableBatch{{a.lane_[0] - b, a.lane_[1] - b}};
}

/**
 * @brief Multiplies lane by lane.
 * @param a The first batch.
 * @param b The second batch.
 * @return The products.
 */
inline PortableBatch operator*(PortableBatch a, PortableBatch b) {
  return PortableBatch{{a.lane_[0] * b.lane_[0], a.lane_[1] * b.lane_[1]}};
}

/**
 * @brief Compares lane by lane.
 * @param a The first batch.
 * @param b The second batch.
 * @return Which lanes are equal.
 */
inline PortableMask operator==(PortableBatch a, PortableBatch b) {
  return PortableMask{{a.lane_[0] == b.lane_[0], a.lane_[1] == b.lane_[1]}};
}

/**
 * @brief Chooses `a` where `mask` holds, `b` elsewhere; a selection copies a value exactly.
 * @param mask The condition.
 * @param a The first value.
 * @param b The second value.
 * @return The chosen value.
 */
inline Scalar select(bool mask, Scalar a, Scalar b) {
  return mask ? a : b;
}

/**
 * @brief Chooses `a` where `mask` holds, `b` elsewhere, lane by lane.
 * @param mask The condition.
 * @param a The first batch.
 * @param b The second batch.
 * @return The chosen values.
 */
inline PortableBatch select(PortableMask mask, PortableBatch a, PortableBatch b) {
  return PortableBatch{{mask.lane_[0] ? a.lane_[0] : b.lane_[0], mask.lane_[1] ? a.lane_[1] : b.lane_[1]}};
}

/**
 * @brief Adds the lanes, lane 0 plus lane 1.
 * @param x The batch.
 * @return The sum.
 */
inline Scalar reduce(PortableBatch x) {
  return x.lane_[0] + x.lane_[1];
}

#if ATL_SIMD_VECTOR

/** @copydoc load */
template <>
inline VectorBatch load<VectorBatch>(const Scalar* data) {
  VectorBatch x;
  std::memcpy(&x, data, sizeof x);
  return x;
}

/** @copydoc store(PortableBatch, Scalar*) */
inline void store(VectorBatch x, Scalar* data) {
  std::memcpy(data, &x, sizeof x);
}

/** @copydoc broadcast */
template <>
inline VectorBatch broadcast<VectorBatch>(Scalar value) {
  return VectorBatch{value, value};
}

/**
 * @copydoc select(PortableMask, PortableBatch, PortableBatch)
 * @pre Each lane of `mask` is all ones or all zeros, as a comparison gives.
 */
inline VectorBatch select(VectorMask mask, VectorBatch a, VectorBatch b) {
  // Bit by bit, through equal-width casts, which reinterpret and do not convert.
  return (VectorBatch)((mask & (VectorMask)a) | (~mask & (VectorMask)b));
}

/** @copydoc reduce(PortableBatch) */
inline Scalar reduce(VectorBatch x) {
  return x[0] + x[1];
}

#endif

/**
 * @brief Keeps `value` where `x` is observed and puts zero where `x` is absent (any NaN).
 * @tparam T A batch type, or `Scalar`.
 * @param x The values tested.
 * @param value The values kept.
 * @return `value` with zeros in the absent lanes.
 */
template <class T>
T keep_present(T x, T value) {
  return select(x == x, value, broadcast<T>(0));
}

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
 * @brief Sums `(x - center)^2` over the observed `x` in `values`, in one pass.
 *
 * A center of 0 gives the plain sum of squares; the mean gives the sum of squared deviations.
 * Where a compiler fuses the multiply and the add, the rounding can differ, and so can whether the sum overflows.
 * A NaN result is only guaranteed to be a NaN.
 *
 * @tparam B The batch type.
 * @param values The values; NaN entries are skipped, even when `center` is not finite.
 * @param center The value subtracted from each `x`.
 * @return The sum of squares.
 */
template <class B = Batch>
Scalar sum_of_squares(SeriesView values, Scalar center = 0) {
  return sum_of<B>(values, [center](auto acc, auto x) {
    const auto d = keep_present(x, x - center);
    return acc + d * d;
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
