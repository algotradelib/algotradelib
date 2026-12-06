// The library's own dense owner and series view (math/dense.hpp), which nothing in the library includes yet.
// It needs no linear algebra backend, so this suite is built with and without Eigen.

#include <algotradelib/src/math/dense.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

// The header must not pull Eigen in: Eigen's Core includes Eigen/Version, which defines this.
#if defined(EIGEN_WORLD_VERSION)
#error "math/dense.hpp included Eigen"
#endif

namespace {

using algotradelib::math::Scalar;
using algotradelib::math::dense_detail::ColMajorMatrix;
using algotradelib::math::dense_detail::dynamic;
using algotradelib::math::dense_detail::Index;
using algotradelib::math::dense_detail::Matrix;
using algotradelib::math::dense_detail::SeriesView;
using algotradelib::math::dense_detail::Vector;

static_assert(std::is_same<Matrix, ColMajorMatrix<dynamic, dynamic>>::value, "Matrix is dynamic by dynamic");
static_assert(std::is_same<Vector, ColMajorMatrix<dynamic, 1>>::value, "Vector is dynamic by 1");

// One layout: a pointer and two sizes; a view is a pointer and a size.
static_assert(sizeof(Matrix) == sizeof(Scalar*) + 2 * sizeof(Index), "a Matrix is a pointer and two sizes");
static_assert(sizeof(Vector) == sizeof(Matrix), "a Vector has the same layout");
static_assert(sizeof(SeriesView) == sizeof(Scalar*) + sizeof(Index), "a view is a pointer and a size");
static_assert(std::is_trivially_copyable<SeriesView>::value, "a view is passed by value");

// A vector of owners relocates by move only if the move cannot throw.
static_assert(std::is_nothrow_move_constructible<Vector>::value, "Vector moves without throwing");
static_assert(std::is_nothrow_move_assignable<Vector>::value, "Vector moves without throwing");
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

static_assert(has_col<const Matrix&>::value, "col on a const matrix");
static_assert(has_col<Matrix&>::value, "col on a matrix");
static_assert(!has_col<Matrix&&>::value, "no col on a temporary matrix");
static_assert(!has_col<const Matrix&&>::value, "no col on a const temporary matrix");

Scalar sum(SeriesView values) {
  Scalar total = 0.0;
  for (Index i = 0; i < values.size(); ++i) {
    total += values[i];
  }
  return total;
}

Vector make_vector(Index size, Scalar first) {
  Vector values(size);
  for (Index i = 0; i < size; ++i) {
    values[i] = first + static_cast<Scalar>(i);
  }
  return values;
}

} // namespace

TEST_CASE("dense owners copy deeply and move out empty", "[math]") {
  Matrix matrix = Matrix::Constant(2, 3, 1.5);
  Vector vector = Vector::Constant(4, -2.0);
  REQUIRE(matrix.rows() == 2);
  REQUIRE(matrix.cols() == 3);
  REQUIRE(matrix.size() == 6);
  REQUIRE(vector.rows() == 4);
  REQUIRE(vector.cols() == 1);
  for (Index i = 0; i < 6; ++i) {
    CHECK(matrix.data()[i] == 1.5);
  }
  for (Index i = 0; i < 4; ++i) {
    CHECK(vector[i] == -2.0);
  }

  // A copy written to leaves the original unchanged.
  Matrix matrix_copy = matrix;
  matrix_copy(1, 2) = 9.0;
  CHECK(matrix(1, 2) == 1.5);
  CHECK(matrix_copy.data() != matrix.data());
  Vector vector_copy = vector;
  vector_copy[0] = 9.0;
  CHECK(vector[0] == -2.0);

  // Copy assignment over a different shape, and onto itself.
  Matrix target = Matrix::Constant(5, 1, 0.0);
  target = matrix_copy;
  REQUIRE(target.rows() == 2);
  REQUIRE(target.cols() == 3);
  CHECK(target(1, 2) == 9.0);
  CHECK(target(0, 0) == 1.5);
  Matrix& same = target;
  target = same;
  CHECK(target.rows() == 2);
  CHECK(target(1, 2) == 9.0);
  Vector vector_target = Vector::Constant(2, 0.0);
  vector_target = vector_copy;
  REQUIRE(vector_target.size() == 4);
  CHECK(vector_target[0] == 9.0);
  CHECK(vector_target.data() != vector_copy.data());
  Vector& same_vector = vector_target;
  vector_target = same_vector;
  CHECK(vector_target.size() == 4);
  CHECK(vector_target[0] == 9.0);

  // Moving takes the buffer and leaves the source empty: 0 x 0 for a Matrix, 0 x 1 for a Vector.
  const Scalar* buffer = matrix_copy.data();
  Matrix moved = std::move(matrix_copy);
  CHECK(moved.data() == buffer);
  CHECK(moved(1, 2) == 9.0);
  CHECK(matrix_copy.data() == nullptr);
  CHECK(matrix_copy.rows() == 0);
  CHECK(matrix_copy.cols() == 0);
  const Scalar* vector_buffer = vector_target.data();
  Vector moved_target = std::move(vector_target);
  CHECK(moved_target.data() == vector_buffer);
  CHECK(moved_target.size() == 4);
  CHECK(vector_target.data() == nullptr);
  CHECK(vector_target.rows() == 0);
  CHECK(vector_target.cols() == 1);
  Vector moved_vector = Vector::Constant(1, 0.0);
  moved_vector = std::move(vector_copy);
  CHECK(moved_vector.size() == 4);
  CHECK(moved_vector[0] == 9.0);
  CHECK(vector_copy.data() == nullptr);
  CHECK(vector_copy.rows() == 0);
  CHECK(vector_copy.cols() == 1);
  matrix = std::move(moved);
  CHECK(matrix.rows() == 2);
  CHECK(matrix.cols() == 3);
  CHECK(matrix(1, 2) == 9.0);
  CHECK(moved.data() == nullptr);
  CHECK(moved.rows() == 0);
  CHECK(moved.cols() == 0);

  // Self-move-assignment keeps the values.
  Vector& alias = moved_vector;
  moved_vector = std::move(alias);
  CHECK(moved_vector.size() == 4);
  CHECK(moved_vector[3] == -2.0);
  Matrix& matrix_alias = matrix;
  matrix = std::move(matrix_alias);
  CHECK(matrix.rows() == 2);
  CHECK(matrix.cols() == 3);
  CHECK(matrix(1, 2) == 9.0);

  // An owner with no elements has no buffer and keeps its sizes through a copy; a move empties it to 0 x 0.
  Matrix empty = Matrix::Constant(0, 3, 0.0);
  CHECK(empty.data() == nullptr);
  Matrix empty_copy = empty;
  CHECK(empty_copy.rows() == 0);
  CHECK(empty_copy.cols() == 3);
  CHECK(empty_copy.data() == nullptr);
  Matrix empty_moved = std::move(empty);
  CHECK(empty_moved.cols() == 3);
  CHECK(empty.rows() == 0);
  CHECK(empty.cols() == 0);
}

TEST_CASE("dense sizes are refused before allocating", "[math]") {
  using algotradelib::math::dense_detail::max_elements;
  constexpr Index biggest = (std::numeric_limits<Index>::max)();

  CHECK_THROWS_AS(Vector(-1), std::invalid_argument);
  CHECK_THROWS_AS(Vector::Constant(-1, 0.0), std::invalid_argument);
  CHECK_THROWS_AS(Matrix::Constant(-1, 2, 0.0), std::invalid_argument);
  CHECK_THROWS_AS(Matrix::Constant(2, -1, 0.0), std::invalid_argument);
  // The product overflows Index, whatever its width; the check divides instead of multiplying.
  CHECK_THROWS_AS(Matrix::Constant(biggest, 2, 0.0), std::length_error);
  CHECK_THROWS_AS(Vector(max_elements + 1), std::length_error);

  // A sized vector starts at zero.
  const Vector zeros(3);
  REQUIRE(zeros.size() == 3);
  CHECK(zeros[2] == 0.0);

  Vector vector = make_vector(3, 1.0);
  CHECK_THROWS_AS(vector.resize(-1), std::invalid_argument);
  CHECK_THROWS_AS(vector.resize(max_elements + 1), std::length_error);
  REQUIRE(vector.size() == 3);
  CHECK(vector[0] == 1.0);
  CHECK(vector[2] == 3.0);

  // A same-size resize keeps the values and the buffer.
  const Scalar* buffer = vector.data();
  vector.resize(3);
  CHECK(vector.data() == buffer);
  CHECK(vector[1] == 2.0);

  vector.resize(5);
  CHECK(vector.size() == 5);
  CHECK(vector.data() != nullptr);
  vector.resize(0);
  CHECK(vector.size() == 0);
  CHECK(vector.data() == nullptr);
}

TEST_CASE("series views cover columns segments and empty shapes", "[math]") {
  Matrix matrix = Matrix::Constant(3, 2, 0.0);
  for (Index c = 0; c < 2; ++c) {
    for (Index r = 0; r < 3; ++r) {
      matrix(r, c) = static_cast<Scalar>(10 * c + r);
    }
  }
  const Matrix& values = matrix;
  for (Index c = 0; c < 2; ++c) {
    const SeriesView column = values.col(c);
    REQUIRE(column.size() == 3);
    for (Index r = 0; r < 3; ++r) {
      CHECK(values(r, c) == static_cast<Scalar>(10 * c + r));
      CHECK(values.data()[r + c * 3] == values(r, c));
      CHECK(column[r] == values(r, c));
    }
  }

  // A write through the owner shows in a view taken before it.
  const SeriesView second = matrix.col(1);
  matrix(2, 1) = 99.0;
  CHECK(second[2] == 99.0);

  const SeriesView first = matrix.col(0);
  const SeriesView middle = first.segment(1, 2);
  REQUIRE(middle.size() == 2);
  CHECK(middle.data() == first.data() + 1);
  CHECK(middle[1] == 2.0);
  CHECK(first.segment(0, 3).size() == 3);
  CHECK(first.segment(3, 0).size() == 0);
  CHECK(first.tail(1)[0] == 2.0);
  CHECK(first.tail(3).data() == first.data());
  CHECK(first.tail(0).size() == 0);

  const SeriesView none(nullptr, 0);
  CHECK(none.size() == 0);
  CHECK(none.segment(0, 0).size() == 0);
  CHECK(none.tail(0).size() == 0);

  // The shape a panel of disjoint series takes under an intersection: no rows, three empty columns.
  const Matrix no_rows = Matrix::Constant(0, 3, 0.0);
  for (Index c = 0; c < 3; ++c) {
    CHECK(no_rows.col(c).size() == 0);
  }

  const std::vector<Scalar> stored{1.0, 2.0, 3.0, 4.0};
  const SeriesView over_stored(stored.data(), static_cast<Index>(stored.size()));
  CHECK(sum(over_stored) == 10.0);
  CHECK(sum(over_stored.segment(1, 2)) == 5.0);

  // The bar row, a std::array in the library, viewed through the pointer constructor.
  std::array<Scalar, 6> bar{};
  for (std::size_t i = 0; i < bar.size(); ++i) {
    bar[i] = static_cast<Scalar>(i + 1);
  }
  const SeriesView bar_view(bar.data(), static_cast<Index>(bar.size()));
  REQUIRE(bar_view.size() == 6);
  CHECK(bar_view[5] == 6.0);
  CHECK(sum(bar_view) == 21.0);

  // A vector converts to a view without a copy.
  const Vector vector = make_vector(4, 1.0);
  const SeriesView vector_view = vector;
  CHECK(vector_view.data() == vector.data());
  CHECK(vector_view.size() == 4);

  // A temporary vector lives until the end of the call it is passed to.
  CHECK(sum(make_vector(3, 1.0)) == 6.0);
}
