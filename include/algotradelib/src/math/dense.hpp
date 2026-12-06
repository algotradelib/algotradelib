#pragma once

// The library's own dense matrix and series view: column-major storage of `Scalar`, with no Eigen.
// Nothing in the library includes this header yet, and its names sit in `math::dense_detail` until they replace the
// Eigen aliases of `math/eigen.hpp`; do not write against them before then.

#include "./scalar.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace algotradelib {
namespace math {

namespace dense_detail {

/** @brief The signed type of sizes, rows, columns and indices (`std::ptrdiff_t`). */
using Index = std::ptrdiff_t;

/**
 * @brief Stands for a size known only at run time, in a `ColMajorMatrix` template argument.
 *
 * `ColMajorMatrix<dynamic, 1>` is `Vector` and `ColMajorMatrix<dynamic, dynamic>` is `Matrix`.
 */
inline constexpr Index dynamic = -1;

class SeriesView;

} // namespace dense_detail

// The storage: the three forms an owner can take, and the size check of the two on the heap.
// Internal for good; `ColMajorMatrix` is the interface.
namespace dense_detail {

// The most elements an owner may hold: min(PTRDIFF_MAX, SIZE_MAX) / sizeof(Scalar), so the element count, its byte
// count in `std::size_t` and any pointer difference inside the buffer all stay representable.
// The minimum is taken in an unsigned type that holds both limits.
constexpr Index max_element_count() {
  using Unsigned = std::common_type_t<std::size_t, std::make_unsigned_t<Index>>;
  const auto index_max = static_cast<Unsigned>((std::numeric_limits<Index>::max)());
  const auto size_max = static_cast<Unsigned>((std::numeric_limits<std::size_t>::max)());
  return static_cast<Index>((std::min)(index_max, size_max) / sizeof(Scalar));
}

inline constexpr Index max_elements = max_element_count();

// Rows * Cols when the fixed shape is valid, and 1 otherwise, so a refused shape reports only its static_assert.
template <Index Rows, Index Cols>
constexpr std::size_t fixed_extent() {
  if (Rows > 0 && Cols > 0 && Rows <= max_elements / Cols) {
    return static_cast<std::size_t>(Rows * Cols);
  }
  return 1;
}

// Checks a heap shape and allocates it; a zero-element shape gets no buffer.
// Throws before allocating: std::invalid_argument for a negative size, std::length_error above max_elements.
inline std::unique_ptr<Scalar[]> allocate(Index rows, Index cols) {
  if (rows < 0 || cols < 0) {
    throw std::invalid_argument("a matrix size must not be negative");
  }
  if (rows != 0 && cols > max_elements / rows) {
    throw std::length_error("a matrix size exceeds the most elements an allocation can hold");
  }
  if (rows == 0 || cols == 0) {
    return nullptr;
  }
  return std::make_unique<Scalar[]>(static_cast<std::size_t>(rows * cols));
}

// A new buffer holding a copy of `count` values; no buffer for none.
inline std::unique_ptr<Scalar[]> copy_of(const Scalar* values, Index count) {
  if (count == 0) {
    return nullptr;
  }
  auto copy = std::make_unique<Scalar[]>(static_cast<std::size_t>(count));
  std::copy_n(values, count, copy.get());
  return copy;
}

// Fixed by fixed: the values inline, no heap, trivially copyable.
// Every other shape that is not dynamic by 1 or dynamic by dynamic (a zero, a negative size, one dynamic dimension with
// a fixed one) lands here and is refused.
template <Index Rows, Index Cols>
struct Storage {
  static_assert(
    Rows > 0 && Cols > 0,
    "ColMajorMatrix: the shapes are fixed by fixed (both positive), dynamic by 1 and dynamic by dynamic"
  );
  static_assert(
    Rows <= 0 || Cols <= 0 || Rows <= max_elements / Cols, "ColMajorMatrix: a fixed shape holds too many elements"
  );

  std::array<Scalar, fixed_extent<Rows, Cols>()> values_{};

  static constexpr Index rows() noexcept {
    return Rows;
  }
  static constexpr Index cols() noexcept {
    return Cols;
  }
  Scalar* data() noexcept {
    return values_.data();
  }
  const Scalar* data() const noexcept {
    return values_.data();
  }
};

// Dynamic by 1: a buffer and the row count; the column count is the constant 1.
template <>
struct Storage<dynamic, 1> {
  std::unique_ptr<Scalar[]> values_;
  Index rows_{0};

  Storage() = default;
  explicit Storage(Index rows) : values_(allocate(rows, 1)), rows_(rows) {}
  Storage(const Storage& other) : values_(copy_of(other.values_.get(), other.rows_)), rows_(other.rows_) {}
  Storage(Storage&& other) noexcept : values_(std::move(other.values_)), rows_(std::exchange(other.rows_, 0)) {}
  Storage& operator=(const Storage& other) {
    Storage copy(other);
    swap(copy);
    return *this;
  }
  Storage& operator=(Storage&& other) noexcept {
    if (this != &other) {
      values_ = std::move(other.values_);
      rows_ = std::exchange(other.rows_, 0);
    }
    return *this;
  }
  ~Storage() = default;

  void swap(Storage& other) noexcept {
    values_.swap(other.values_);
    std::swap(rows_, other.rows_);
  }
  Index rows() const noexcept {
    return rows_;
  }
  static constexpr Index cols() noexcept {
    return 1;
  }
  Scalar* data() noexcept {
    return values_.get();
  }
  const Scalar* data() const noexcept {
    return values_.get();
  }
};

// Dynamic by dynamic: a buffer, the row count and the column count.
template <>
struct Storage<dynamic, dynamic> {
  std::unique_ptr<Scalar[]> values_;
  Index rows_{0};
  Index cols_{0};

  Storage() = default;
  Storage(Index rows, Index cols) : values_(allocate(rows, cols)), rows_(rows), cols_(cols) {}
  Storage(const Storage& other)
  : values_(copy_of(other.values_.get(), other.rows_ * other.cols_)), rows_(other.rows_), cols_(other.cols_) {}
  Storage(Storage&& other) noexcept
  : values_(std::move(other.values_)), rows_(std::exchange(other.rows_, 0)), cols_(std::exchange(other.cols_, 0)) {}
  Storage& operator=(const Storage& other) {
    Storage copy(other);
    swap(copy);
    return *this;
  }
  Storage& operator=(Storage&& other) noexcept {
    if (this != &other) {
      values_ = std::move(other.values_);
      rows_ = std::exchange(other.rows_, 0);
      cols_ = std::exchange(other.cols_, 0);
    }
    return *this;
  }
  ~Storage() = default;

  void swap(Storage& other) noexcept {
    values_.swap(other.values_);
    std::swap(rows_, other.rows_);
    std::swap(cols_, other.cols_);
  }
  Index rows() const noexcept {
    return rows_;
  }
  Index cols() const noexcept {
    return cols_;
  }
  Scalar* data() noexcept {
    return values_.get();
  }
  const Scalar* data() const noexcept {
    return values_.get();
  }
};

} // namespace dense_detail

namespace dense_detail {

/**
 * @brief A dense, column-major matrix of `Scalar` that owns its values.
 *
 * Use it through its aliases, `Matrix` (sizes known at run time) and `Vector` (one column), or with fixed sizes, as
 * the bar row `ColMajorMatrix<6, 1>`.
 * The allowed shapes are fixed by fixed (both positive, held inline with no heap allocation), `dynamic` by 1 and
 * `dynamic` by `dynamic` (held on the heap); any other shape does not compile.
 * A function meant for one shape, such as `resize`, does not compile on another.
 *
 * Element `(row, col)` is at `data()[row + col * rows()]`, so a column is contiguous and binds to a `SeriesView`
 * without a copy.
 * Copying copies the values; moving a `Matrix` or a `Vector` takes the buffer and leaves the source empty (`0 x 0` or
 * `0 x 1`), while moving a fixed matrix copies its values and leaves the source as it was.
 *
 * For linear algebra, map the buffer with Eigen, spelling out the layout so that a project's
 * `EIGEN_DEFAULT_TO_ROW_MAJOR` cannot change it:
 *
 * ```cpp
 * Eigen::Map<const Eigen::Matrix<double, Eigen::Dynamic, Eigen::Dynamic, Eigen::ColMajor>> m(
 *   x.data(), x.rows(), x.cols()
 * );
 * ```
 *
 * @tparam Rows The number of rows, or `dynamic`.
 * @tparam Cols The number of columns, or `dynamic`.
 */
template <Index Rows, Index Cols>
class ColMajorMatrix {
public:
  /**
   * @brief Makes a `0 x 0` `Matrix`, a `0 x 1` `Vector`, or a fixed matrix whose values are unspecified.
   */
  ColMajorMatrix() = default;

  /**
   * @brief Makes a `Vector` of `size` entries whose values are unspecified; only for `Vector`.
   *
   * @param size The number of entries.
   * @throws std::invalid_argument If `size` is negative.
   * @throws std::length_error If `size` is above the most elements an allocation can hold.
   * @throws std::bad_alloc If the allocation fails.
   */
  explicit ColMajorMatrix(Index size) {
    static_assert(Rows == dynamic && Cols == 1, "ColMajorMatrix(size) is only for a Vector (dynamic by 1)");
    if constexpr (Rows == dynamic && Cols == 1) {
      storage_ = Storage(size);
    }
  }

  /**
   * @brief Makes a `Matrix` with every entry equal to `value`; only for `Matrix`.
   *
   * @param rows The number of rows.
   * @param cols The number of columns.
   * @param value The value of every entry.
   * @return A `rows` by `cols` matrix.
   * @throws std::invalid_argument If `rows` or `cols` is negative.
   * @throws std::length_error If `rows * cols` is above the most elements an allocation can hold.
   * @throws std::bad_alloc If the allocation fails.
   */
  static ColMajorMatrix Constant(Index rows, Index cols, Scalar value) {
    static_assert(
      Rows == dynamic && Cols == dynamic, "Constant(rows, cols, value) is only for a Matrix (dynamic by dynamic)"
    );
    ColMajorMatrix result;
    if constexpr (Rows == dynamic && Cols == dynamic) {
      result.storage_ = Storage(rows, cols);
    }
    std::fill_n(result.data(), result.size(), value);
    return result;
  }

  /**
   * @brief Makes a `Vector` with every entry equal to `value`; only for `Vector`.
   *
   * @param size The number of entries.
   * @param value The value of every entry.
   * @return A vector of `size` entries.
   * @throws std::invalid_argument If `size` is negative.
   * @throws std::length_error If `size` is above the most elements an allocation can hold.
   * @throws std::bad_alloc If the allocation fails.
   */
  static ColMajorMatrix Constant(Index size, Scalar value) {
    static_assert(Rows == dynamic && Cols == 1, "Constant(size, value) is only for a Vector (dynamic by 1)");
    ColMajorMatrix result;
    if constexpr (Rows == dynamic && Cols == 1) {
      result.storage_ = Storage(size);
    }
    std::fill_n(result.data(), result.size(), value);
    return result;
  }

  /**
   * @brief Makes a fixed matrix with every entry equal to `value`; only for fixed sizes.
   *
   * @param value The value of every entry.
   * @return A `Rows` by `Cols` matrix.
   */
  static ColMajorMatrix Constant(Scalar value) {
    static_assert(Rows != dynamic && Cols != dynamic, "Constant(value) is only for a fixed-size matrix");
    ColMajorMatrix result;
    std::fill_n(result.data(), result.size(), value);
    return result;
  }

  /**
   * @brief Returns the number of rows.
   *
   * @return The number of rows.
   */
  Index rows() const noexcept {
    return storage_.rows();
  }

  /**
   * @brief Returns the number of columns.
   *
   * @return The number of columns: `1` for a `Vector`.
   */
  Index cols() const noexcept {
    return storage_.cols();
  }

  /**
   * @brief Returns the number of entries.
   *
   * @return `rows() * cols()`.
   */
  Index size() const noexcept {
    return rows() * cols();
  }

  /**
   * @brief Returns the values, column after column.
   *
   * @return A pointer to `size()` values, entry `(row, col)` at `row + col * rows()`; null when `size()` is `0`.
   *   It stays valid until the matrix is destroyed, assigned to, moved from or resized to another size.
   */
  Scalar* data() noexcept {
    return storage_.data();
  }

  /**
   * @brief Returns the values, column after column, read-only.
   *
   * @return A pointer to `size()` values, entry `(row, col)` at `row + col * rows()`; null when `size()` is `0`.
   *   It stays valid until the matrix is destroyed, assigned to, moved from or resized to another size.
   */
  const Scalar* data() const noexcept {
    return storage_.data();
  }

  /**
   * @brief Returns an entry.
   *
   * Requires `0 <= row < rows()` and `0 <= col < cols()`: checked by `assert` in a build without `NDEBUG`, and
   * undefined behaviour otherwise.
   *
   * @param row The row.
   * @param col The column.
   * @return A reference to entry `(row, col)`.
   */
  Scalar& operator()(Index row, Index col) {
    assert(0 <= row && row < rows() && 0 <= col && col < cols());
    return data()[row + col * rows()];
  }

  /**
   * @brief Returns an entry, read-only.
   *
   * Requires `0 <= row < rows()` and `0 <= col < cols()`: checked by `assert` in a build without `NDEBUG`, and
   * undefined behaviour otherwise.
   *
   * @param row The row.
   * @param col The column.
   * @return A reference to entry `(row, col)`.
   */
  const Scalar& operator()(Index row, Index col) const {
    assert(0 <= row && row < rows() && 0 <= col && col < cols());
    return data()[row + col * rows()];
  }

  /**
   * @brief Returns an entry of a one-column matrix (a `Vector` or a fixed column); only for one column.
   *
   * Requires `0 <= i < size()`: checked by `assert` in a build without `NDEBUG`, and undefined behaviour otherwise.
   *
   * @param i The index.
   * @return A reference to entry `i`.
   */
  Scalar& operator[](Index i) {
    static_assert(Cols == 1, "operator[] is only for a one-column matrix");
    assert(0 <= i && i < size());
    return data()[i];
  }

  /**
   * @brief Returns an entry of a one-column matrix, read-only; only for one column.
   *
   * Requires `0 <= i < size()`: checked by `assert` in a build without `NDEBUG`, and undefined behaviour otherwise.
   *
   * @param i The index.
   * @return A reference to entry `i`.
   */
  const Scalar& operator[](Index i) const {
    static_assert(Cols == 1, "operator[] is only for a one-column matrix");
    assert(0 <= i && i < size());
    return data()[i];
  }

  /**
   * @brief Returns a read-only view of one column, without a copy.
   *
   * Requires `0 <= c < cols()`: checked by `assert` in a build without `NDEBUG`, and undefined behaviour otherwise.
   * A column of a matrix with no rows is an empty view.
   * The view follows the rules of a view of an owner (see `SeriesView`); it cannot be taken from a temporary matrix.
   *
   * @param c The column.
   * @return A view of the `rows()` values of column `c`.
   */
  SeriesView col(Index c) const&;

  /** @brief Not allowed: a view of a column of a temporary matrix would dangle. */
  SeriesView col(Index c) const&& = delete;

  /**
   * @brief Changes the number of entries of a `Vector`; only for `Vector`.
   *
   * To another size, the values afterwards are unspecified, and every view and pointer into the vector is invalid.
   * To the same size, nothing changes, and the values are kept.
   * Resizing to `0` releases the buffer.
   * If it throws, the vector is unchanged.
   *
   * @param size The new number of entries.
   * @throws std::invalid_argument If `size` is negative.
   * @throws std::length_error If `size` is above the most elements an allocation can hold.
   * @throws std::bad_alloc If the allocation fails.
   */
  void resize(Index size) {
    static_assert(Rows == dynamic && Cols == 1, "resize(size) is only for a Vector (dynamic by 1)");
    if constexpr (Rows == dynamic && Cols == 1) {
      if (size == storage_.rows_) {
        return;
      }
      Storage fresh(size);
      storage_.swap(fresh);
    }
  }

private:
  using Storage = dense_detail::Storage<Rows, Cols>;

  Storage storage_;
};

/**
 * @brief A dense matrix whose sizes are known at run time: `ColMajorMatrix<dynamic, dynamic>`.
 */
using Matrix = ColMajorMatrix<dynamic, dynamic>;

/**
 * @brief A dense column vector whose size is known at run time: `ColMajorMatrix<dynamic, 1>`.
 */
using Vector = ColMajorMatrix<dynamic, 1>;

/**
 * @brief A read-only view of one series: a pointer to contiguous values and their count.
 *
 * It owns nothing and is cheap to copy; functions over one series take it by value.
 * It binds without a copy to a `Vector`, a fixed one-column matrix, a column of a `Matrix` (`Matrix::col`), or a
 * pointer and a count.
 *
 * A view of an owner stays valid until the owner is destroyed, assigned to, moved from or resized to another size.
 * Writes through the owner do not invalidate it; the view reads the new values.
 */
class SeriesView {
public:
  /**
   * @brief Views `size` values starting at `data`.
   *
   * Requires `size >= 0` and a non-null `data` when `size > 0`, checked by `assert` in a build without `NDEBUG`, and
   * `size` live contiguous values at `data` for as long as the view is read.
   * A non-null `data` with `size` `0`, such as the end of an array, is a valid empty view, and so is
   * `SeriesView(nullptr, 0)`.
   *
   * @param data The first value.
   * @param size The number of values.
   */
  SeriesView(const Scalar* data, Index size) noexcept : data_(data), size_(size) {
    assert(size >= 0 && (data != nullptr || size == 0));
  }

  /**
   * @brief Views a `Vector` or a fixed one-column matrix, such as the bar row.
   *
   * The conversion is implicit, so a function taking a view accepts the vector itself.
   * A temporary vector passed to such a function lives until the end of the call's full expression, so
   * `f(make_vector())` is safe; a view stored from a temporary dangles:
   *
   * ```cpp
   * SeriesView v = make_vector(); // dangles: the vector is destroyed here
   * SeriesView w = ColMajorMatrix<6, 1>::Constant(0.0); // dangles too
   * ```
   *
   * @tparam Rows The vector's number of rows, or `dynamic`.
   * @param vector The vector to view.
   */
  template <Index Rows>
  SeriesView(const ColMajorMatrix<Rows, 1>& vector) noexcept : data_(vector.data()), size_(vector.size()) {}

  /**
   * @brief Returns the number of values.
   *
   * @return The number of values.
   */
  Index size() const noexcept {
    return size_;
  }

  /**
   * @brief Returns the first value.
   *
   * @return A pointer to `size()` contiguous values; it may be null when `size()` is `0`.
   */
  const Scalar* data() const noexcept {
    return data_;
  }

  /**
   * @brief Returns a value.
   *
   * Requires `0 <= i < size()`: checked by `assert` in a build without `NDEBUG`, and undefined behaviour otherwise.
   *
   * @param i The index.
   * @return A reference to value `i`.
   */
  const Scalar& operator[](Index i) const {
    assert(0 <= i && i < size_);
    return data_[i];
  }

  /**
   * @brief Returns a view of `n` consecutive values starting at `start`.
   *
   * Requires `0 <= start <= size()` and `0 <= n <= size() - start`: checked by `assert` in a build without `NDEBUG`,
   * and undefined behaviour otherwise.
   *
   * @param start The first value of the segment.
   * @param n The number of values.
   * @return A view of values `start` to `start + n - 1`, valid as long as this view's values are.
   */
  SeriesView segment(Index start, Index n) const {
    assert(0 <= start && start <= size_ && 0 <= n && n <= size_ - start);
    return SeriesView(data_ + start, n);
  }

  /**
   * @brief Returns a view of the last `n` values.
   *
   * Requires `0 <= n <= size()`: checked by `assert` in a build without `NDEBUG`, and undefined behaviour otherwise.
   *
   * @param n The number of values.
   * @return A view of the last `n` values, valid as long as this view's values are.
   */
  SeriesView tail(Index n) const {
    assert(0 <= n && n <= size_);
    return SeriesView(data_ + (size_ - n), n);
  }

private:
  const Scalar* data_;
  Index size_;
};

template <Index Rows, Index Cols>
SeriesView ColMajorMatrix<Rows, Cols>::col(Index c) const& {
  assert(0 <= c && c < cols());
  return SeriesView(data() + c * rows(), rows());
}

} // namespace dense_detail

} // namespace math
} // namespace algotradelib
