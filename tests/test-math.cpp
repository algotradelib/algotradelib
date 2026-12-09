// The library's own dense owner and series view (math/matrix.hpp), and the reductions that skip absent values (math/simd.hpp), both through <algotradelib/math>.
// More cases are in the lab suite; the first case reaches every line of matrix.hpp.

#include <algotradelib/math>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <utility>

// The header must not pull Eigen in: Eigen's Core includes Eigen/Version, which defines this.
#if defined(EIGEN_WORLD_VERSION)
#error "<algotradelib/math> included Eigen"
#endif

namespace {

using algotradelib::math::Matrix;
using algotradelib::math::missing;
using algotradelib::math::observed;
using algotradelib::math::Scalar;
using algotradelib::math::SeriesView;
using algotradelib::math::undefined;
using algotradelib::math::Vector;
using algotradelib::math::matrix_detail::max_elements;

// A vector of owners relocates by move only if the move cannot throw; a copy can fail to allocate.
static_assert(std::is_nothrow_move_constructible<Matrix>::value, "Matrix moves without throwing");
static_assert(std::is_nothrow_move_assignable<Matrix>::value, "Matrix moves without throwing");
static_assert(
  !std::is_nothrow_copy_assignable<Vector>::value, "a copy assignment can fail to allocate and must be able to throw"
);

// A column view of a temporary matrix would dangle, so `col` is deleted on an rvalue.
template <typename T, typename = void>
struct has_col : std::false_type {};
template <typename T>
struct has_col<T, std::void_t<decltype(std::declval<T>().col(0))>> : std::true_type {};

static_assert(!has_col<Matrix&&>::value, "no col on a temporary matrix");
static_assert(!has_col<const Matrix&&>::value, "no col on a const temporary matrix");

} // namespace

TEST_CASE("dense owners and series views", "[math]") {
  const Vector zeros(3);
  CHECK(zeros[2] == 0.0);
  Matrix matrix = Matrix::Constant(2, 3, 1.5);
  matrix(1, 2) = 9.0;
  Vector vector = Vector::Constant(4, 2.0);
  vector[3] = 5.0;

  // A copy, constructed or assigned, owns its own buffer; a self-copy keeps the values.
  Matrix copy = matrix;
  copy(1, 2) = 0.0;
  CHECK(matrix(1, 2) == 9.0);
  Vector target(1);
  target = vector;
  target[3] = 0.0;
  CHECK(vector[3] == 5.0);
  Vector& same = vector;
  vector = same;
  CHECK(vector[3] == 5.0);

  // A move takes the buffer and leaves the source empty.
  const Scalar* buffer = matrix.data();
  const Matrix moved = std::move(matrix);
  CHECK(moved.data() == buffer);
  CHECK(moved(1, 2) == 9.0);
  CHECK(matrix.size() == 0);

  // Sizes are checked before allocating; the oversized ones do not depend on the width of Index.
  CHECK_THROWS_AS(Matrix::Constant(-1, 2, 0.0), std::invalid_argument);
  CHECK_THROWS_AS(Matrix::Constant(2, -1, 0.0), std::invalid_argument);
  CHECK_THROWS_AS(Vector(-1), std::invalid_argument);
  CHECK_THROWS_AS(Matrix::Constant(max_elements, 2, 0.0), std::length_error);
  CHECK_THROWS_AS(vector.resize(max_elements + 1), std::length_error);

  // A same-size resize keeps the buffer; another size replaces it.
  buffer = vector.data();
  vector.resize(4);
  CHECK(vector.data() == buffer);
  vector.resize(0);
  CHECK(vector.data() == nullptr);

  // An owner with no rows has no buffer, keeps its shape through a copy, and has empty columns.
  const Matrix no_rows = Matrix::Constant(0, 3, 0.0);
  const Matrix no_rows_copy = no_rows;
  CHECK(no_rows_copy.cols() == 3);
  CHECK(no_rows.col(2).size() == 0);

  // A view reads a column or a vector in place.
  CHECK(moved.col(2)[1] == moved(1, 2));
  const SeriesView view = target;
  CHECK(view.segment(1, 2).data() == target.data() + 1);
  CHECK(view.tail(1)[0] == 0.0);
}

// Both batch forms are compiled wherever both exist, so this compares the struct form MSVC takes with the vector form GCC and Clang take; ASan sees any read past the end of the buffer.
TEST_CASE("reductions skip absent values", "[math]") {
  namespace simd = algotradelib::math::simd;
  // Distinct small integers and a dyadic mean, so every sum is exact in any order and `==` holds.
  alignas(16) Scalar buffer[18];
  for (int k = 0; k < 18; ++k) {
    buffer[k] = static_cast<Scalar>(k + 1);
  }
  buffer[3] = missing(); // in the first block of eight
  buffer[9] = undefined(); // in the tail for lengths 10 to 15, in the second block for 16
  Scalar absent[11];
  for (Scalar& x : absent) {
    x = missing();
  }
  absent[2] = undefined();
  absent[9] = -undefined();
  const Scalar mean = 0.5;

  const auto check = [mean](const Scalar* data, std::ptrdiff_t size) {
    CAPTURE(size);
    const SeriesView values(data, size);
    std::ptrdiff_t count = 0;
    Scalar sum = 0;
    Scalar squared = 0;
    for (std::ptrdiff_t i = 0; i < size; ++i) {
      if (observed(data[i])) {
        ++count;
        sum += data[i];
        squared += (data[i] - mean) * (data[i] - mean);
      }
    }
    const auto centered = [&values, mean](auto batch) {
      Vector out(values.size());
      simd::transform<decltype(batch)>(values, out.data(), [mean](auto x) {
        return x - mean;
      });
      return out;
    };
    CHECK(simd::count_observed(values) == count);
    CHECK(simd::count_observed(values, 3) == count);
    CHECK(simd::sum_observed(values) == sum);
    CHECK(simd::sum_of_squares(values - mean) == squared);
    CHECK(simd::count_observed<simd::PortableBatch>(values) == count);
    CHECK(simd::sum_observed<simd::PortableBatch>(values) == sum);
    CHECK(simd::sum_of_squares<simd::PortableBatch>(centered(simd::PortableBatch{})) == squared);
#if ATL_SIMD_VECTOR
    CHECK(simd::count_observed<simd::VectorBatch>(values) == count);
    CHECK(simd::sum_observed<simd::VectorBatch>(values) == sum);
    CHECK(simd::sum_of_squares<simd::VectorBatch>(centered(simd::VectorBatch{})) == squared);
#endif
  };

  check(nullptr, 0);
  // Every tail length with no block and with one, and two blocks.
  for (std::ptrdiff_t size = 0; size <= 16; ++size) {
    check(buffer, size);
  }
  // Eight bytes off 16-byte alignment, ending at the end of the buffer.
  check(buffer + 1, 17);
  check(absent, 11);

#if ATL_SIMD_VECTOR
  // Inexact values, so a different order of additions would change the bits; the count and the sum have no multiplication, so no contraction can either.
  Scalar inexact[37];
  for (int k = 0; k < 37; ++k) {
    inexact[k] = k % 7 == 3 ? missing() : static_cast<Scalar>(k) / 3.0 + 0.1;
  }
  const SeriesView values(inexact, 37);
  const Scalar portable = simd::sum_observed<simd::PortableBatch>(values);
  const Scalar vector = simd::sum_observed<simd::VectorBatch>(values);
  CHECK(std::memcmp(&portable, &vector, sizeof portable) == 0);
  CHECK(simd::count_observed<simd::PortableBatch>(values) == simd::count_observed<simd::VectorBatch>(values));
#endif
}
