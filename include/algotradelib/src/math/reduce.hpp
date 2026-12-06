#pragma once

// Reductions over contiguous values that skip absent ones (any NaN), for the statistics in `analytics`.
// `reduce_detail` is not public API.
//
// Every reduction takes a `SeriesView`, which holds a valid pointer and length; only `load_pair` takes an address.
// The kernels read through the view's `data()`, not its checked `operator[]`, so a debug build checks no element.
//
// `ATL_REDUCE_VECTOR` (internal) is 1 where GCC/Clang vector extensions are available (GCC, Clang, Apple Clang, clang-cl, Intel oneAPI) and 0 elsewhere (MSVC, Intel classic, NVHPC).
// The vector kernels use 16-byte vectors, one NEON or SSE2 register, so they need no compiler flag; the portable kernels are standard C++ and compile everywhere.
// Both are compiled where both exist; `count_sum` and `squared_deviation` choose between them.

#include "./matrix.hpp"
#include "./scalar.hpp"

#include <cstddef>
#include <cstring>

// Nested: `#if defined(__has_attribute) && __has_attribute(...)` fails to preprocess where the probe is absent.
#if defined(__has_attribute)
#if __has_attribute(vector_size) && (defined(__clang__) || defined(__GNUC__)) && !defined(__INTEL_COMPILER) && \
  !defined(__NVCOMPILER) && !defined(__PGI)
#define ATL_REDUCE_VECTOR 1
#endif
#endif
#ifndef ATL_REDUCE_VECTOR
#define ATL_REDUCE_VECTOR 0
#endif

namespace algotradelib {
namespace math {
namespace reduce_detail {

// How many values are observed, and their sum.
struct CountSum {
  std::ptrdiff_t count_{0};
  Scalar sum_{0};
};

// Four named accumulators, so that additions overlap and no compiler has to unroll a loop to keep them in registers.
inline CountSum count_sum_portable(SeriesView values) {
  Scalar s0{0}, s1{0}, s2{0}, s3{0};
  std::ptrdiff_t count = 0;
  std::ptrdiff_t i = 0;
  for (; values.size() - i >= 4; i += 4) {
    const Scalar x0 = values.data()[i];
    const Scalar x1 = values.data()[i + 1];
    const Scalar x2 = values.data()[i + 2];
    const Scalar x3 = values.data()[i + 3];
    s0 += x0 == x0 ? x0 : Scalar{0};
    s1 += x1 == x1 ? x1 : Scalar{0};
    s2 += x2 == x2 ? x2 : Scalar{0};
    s3 += x3 == x3 ? x3 : Scalar{0};
    count += (x0 == x0) + (x1 == x1) + (x2 == x2) + (x3 == x3);
  }
  CountSum result;
  result.sum_ = (s0 + s1) + (s2 + s3);
  for (; i < values.size(); ++i) {
    const Scalar x = values.data()[i];
    result.sum_ += x == x ? x : Scalar{0};
    count += x == x;
  }
  result.count_ = count;
  return result;
}

// The sum of squared deviations from `mean` over the observed values.
// An absent value's deviation is zeroed before it is squared, so it adds exactly zero even when `mean` is not finite.
inline Scalar squared_deviation_portable(SeriesView values, Scalar mean) {
  Scalar q0{0}, q1{0}, q2{0}, q3{0};
  std::ptrdiff_t i = 0;
  for (; values.size() - i >= 4; i += 4) {
    const Scalar x0 = values.data()[i];
    const Scalar x1 = values.data()[i + 1];
    const Scalar x2 = values.data()[i + 2];
    const Scalar x3 = values.data()[i + 3];
    const Scalar d0 = x0 == x0 ? x0 - mean : Scalar{0};
    const Scalar d1 = x1 == x1 ? x1 - mean : Scalar{0};
    const Scalar d2 = x2 == x2 ? x2 - mean : Scalar{0};
    const Scalar d3 = x3 == x3 ? x3 - mean : Scalar{0};
    q0 += d0 * d0;
    q1 += d1 * d1;
    q2 += d2 * d2;
    q3 += d3 * d3;
  }
  Scalar squared = (q0 + q1) + (q2 + q3);
  for (; i < values.size(); ++i) {
    const Scalar x = values.data()[i];
    const Scalar d = x == x ? x - mean : Scalar{0};
    squared += d * d;
  }
  return squared;
}

#if ATL_REDUCE_VECTOR

// Two values in one 16-byte vector; a comparison gives a mask of the same size, all ones where it holds.
typedef Scalar Pair __attribute__((vector_size(16)));
using PairMask = decltype(Pair{} == Pair{});
static_assert(sizeof(PairMask) == sizeof(Pair), "a comparison mask has the size of the vector it compares");

// Copies two values into a vector: no alignment needed, and no access through a vector type aliases the input.
inline Pair load_pair(const Scalar* data) {
  Pair x;
  std::memcpy(&x, data, sizeof x);
  return x;
}

// Adds the observed lanes of `x` to `sum` and their number to `count` (a true mask lane is -1).
inline void add_observed(Pair x, Pair& sum, PairMask& count) {
  const PairMask present = x == x;
  sum += (Pair)((PairMask)x & present);
  count -= present;
}

// Adds the squared deviations of the observed lanes of `x` to `squared`, the deviation zeroed before squaring.
inline void add_squared(Pair x, Scalar mean, Pair& squared) {
  const PairMask present = x == x;
  const Pair deviation = (Pair)((PairMask)(x - mean) & present);
  squared += deviation * deviation;
}

// As `count_sum_portable`, with four vector accumulators of two lanes each.
inline CountSum count_sum_vector(SeriesView values) {
  Pair s0{}, s1{}, s2{}, s3{};
  PairMask c0{}, c1{}, c2{}, c3{};
  std::ptrdiff_t i = 0;
  for (; values.size() - i >= 8; i += 8) {
    add_observed(load_pair(values.data() + i), s0, c0);
    add_observed(load_pair(values.data() + i + 2), s1, c1);
    add_observed(load_pair(values.data() + i + 4), s2, c2);
    add_observed(load_pair(values.data() + i + 6), s3, c3);
  }
  const Pair sum = (s0 + s1) + (s2 + s3);
  const PairMask count = (c0 + c1) + (c2 + c3);
  CountSum result;
  result.sum_ = sum[0] + sum[1];
  result.count_ = static_cast<std::ptrdiff_t>(count[0] + count[1]);
  for (; i < values.size(); ++i) {
    const Scalar x = values.data()[i];
    result.sum_ += x == x ? x : Scalar{0};
    result.count_ += x == x;
  }
  return result;
}

// As `squared_deviation_portable`, with four vector accumulators of two lanes each.
inline Scalar squared_deviation_vector(SeriesView values, Scalar mean) {
  Pair q0{}, q1{}, q2{}, q3{};
  std::ptrdiff_t i = 0;
  for (; values.size() - i >= 8; i += 8) {
    add_squared(load_pair(values.data() + i), mean, q0);
    add_squared(load_pair(values.data() + i + 2), mean, q1);
    add_squared(load_pair(values.data() + i + 4), mean, q2);
    add_squared(load_pair(values.data() + i + 6), mean, q3);
  }
  const Pair q = (q0 + q1) + (q2 + q3);
  Scalar squared = q[0] + q[1];
  for (; i < values.size(); ++i) {
    const Scalar x = values.data()[i];
    const Scalar d = x == x ? x - mean : Scalar{0};
    squared += d * d;
  }
  return squared;
}

#endif

// How many of `values` are observed, and their sum.
inline CountSum count_sum(SeriesView values) {
#if ATL_REDUCE_VECTOR
  return count_sum_vector(values);
#else
  return count_sum_portable(values);
#endif
}

// The sum of `(x - mean)^2` over the observed `x` in `values`.
inline Scalar squared_deviation(SeriesView values, Scalar mean) {
#if ATL_REDUCE_VECTOR
  return squared_deviation_vector(values, mean);
#else
  return squared_deviation_portable(values, mean);
#endif
}

} // namespace reduce_detail
} // namespace math
} // namespace algotradelib
