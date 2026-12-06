#pragma once

// The library's own dense matrix and series view, with no Eigen.
// Nothing in the library includes this header yet; its names stay in `math::dense_detail` until they replace the
// Eigen aliases of `math/eigen.hpp`, so do not write against them before then.
// Its preconditions are checked by `assert`, so translation units that share these definitions must agree on `NDEBUG`.

#include "./scalar.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace algotradelib {
namespace math {

namespace dense_detail {

/** @brief The signed type of sizes and indices (`std::ptrdiff_t`). */
using Index = std::ptrdiff_t;

/** @brief A size known only at run time, as a `ColMajorMatrix` template argument. */
inline constexpr Index dynamic = -1;

template <Index Rows, Index Cols>
class ColMajorMatrix;

} // namespace dense_detail

// The storage of a ColMajorMatrix: fixed shapes inline, the two run-time shapes on the heap.
namespace dense_detail {

// The most elements an owner may hold, so that byte counts and pointer differences stay representable.
inline constexpr Index max_elements = (std::numeric_limits<Index>::max)() / static_cast<Index>(sizeof(Scalar));

// Fixed by fixed.
template <Index Rows, Index Cols>
struct Storage {
  static_assert(
    Rows > 0 && Cols > 0 && Rows <= max_elements / Cols,
    "ColMajorMatrix: the shapes are fixed by fixed (positive and bounded), dynamic by 1 and dynamic by dynamic"
  );

  std::array<Scalar, static_cast<std::size_t>(Rows* Cols)> values_{};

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

// Dynamic by 1 or dynamic by dynamic: a buffer (none when empty), the row count, and the column count if dynamic.
template <Index Cols>
struct Storage<dynamic, Cols> {
  static_assert(
    Cols == 1 || Cols == dynamic,
    "ColMajorMatrix: the shapes are fixed by fixed (both positive), dynamic by 1 and dynamic by dynamic"
  );

  std::unique_ptr<Scalar[]> values_;
  std::array<Index, Cols == dynamic ? 2 : 1> sizes_{};

  Storage() = default;
  Storage(Index rows, Index cols) {
    if (rows < 0 || cols < 0) {
      throw std::invalid_argument("a matrix size must not be negative");
    }
    if (rows != 0 && cols > max_elements / rows) {
      throw std::length_error("a matrix size exceeds the most elements an allocation can hold");
    }
    if (rows != 0 && cols != 0) {
      values_ = std::make_unique<Scalar[]>(static_cast<std::size_t>(rows * cols));
    }
    sizes_[0] = rows;
    if constexpr (Cols == dynamic) {
      sizes_[1] = cols;
    }
  }
  Storage(const Storage& other) : Storage(other.rows(), other.cols()) {
    if (values_) {
      std::copy_n(other.data(), rows() * cols(), data());
    }
  }
  Storage(Storage&& other) noexcept {
    swap(other);
  }
  // Copy-and-swap, so a failed allocation leaves the target unchanged.
  // Not one by-value operator=: it would be noexcept, and so would the owner's copy assignment, which then terminates.
  Storage& operator=(const Storage& other) {
    Storage copy(other);
    swap(copy);
    return *this;
  }
  Storage& operator=(Storage&& other) noexcept {
    Storage moved(std::move(other));
    swap(moved);
    return *this;
  }

  void swap(Storage& other) noexcept {
    values_.swap(other.values_);
    sizes_.swap(other.sizes_);
  }
  Index rows() const noexcept {
    return sizes_[0];
  }
  Index cols() const noexcept {
    return Cols == dynamic ? sizes_.back() : Cols;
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
 * @brief A read-only view of contiguous values: a pointer and a count.
 *
 * It owns nothing; pass it by value.
 * A view of an owner is valid until the owner is destroyed, assigned to, moved from or resized to another size.
 * A same-size `resize` and a self-move keep it valid, and writes through the owner show in it.
 */
class SeriesView {
public:
  /**
   * @brief Views `size` values at `data`, which must stay alive while the view is read.
   *
   * @pre `size >= 0`, and `data` is not null if `size > 0` (asserted; undefined behaviour under `NDEBUG`).
   * @param data The first value; may be null when `size` is `0`.
   * @param size The number of values.
   */
  SeriesView(const Scalar* data, Index size) noexcept : data_(data), size_(size) {
    assert(size >= 0 && (data != nullptr || size == 0));
  }

  /**
   * @brief Views a `Vector` or a fixed one-column matrix (implicit).
   *
   * A temporary passed to a function taking a view lives until the call ends.
   * A view stored from a temporary dangles after the statement, a fixed one-column owner's included:
   * `SeriesView v = make_vector();` and `SeriesView w = ColMajorMatrix<6, 1>::Constant(0.0);`.
   *
   * @tparam Rows The vector's number of rows, or `dynamic`.
   * @param vector The vector to view.
   */
  template <Index Rows>
  SeriesView(const ColMajorMatrix<Rows, 1>& vector) noexcept : data_(vector.data()), size_(vector.size()) {}

  /**
   * @brief The number of values.
   * @return The number of values.
   */
  Index size() const noexcept {
    return size_;
  }

  /**
   * @brief The first value.
   * @return A pointer to the first value; may be null when `size()` is `0`.
   */
  const Scalar* data() const noexcept {
    return data_;
  }

  /**
   * @brief Reads value `i`.
   * @pre `0 <= i < size()` (asserted; undefined behaviour under `NDEBUG`).
   * @param i The index.
   * @return Value `i`.
   */
  const Scalar& operator[](Index i) const {
    assert(0 <= i && i < size_);
    return data_[i];
  }

  /**
   * @brief A view of `n` consecutive values starting at `start`.
   * @pre `0 <= start <= size()` and `0 <= n <= size() - start` (asserted; undefined behaviour under `NDEBUG`).
   * @param start The first value.
   * @param n The number of values.
   * @return A view of values `start` to `start + n - 1`.
   */
  SeriesView segment(Index start, Index n) const {
    assert(0 <= start && start <= size_ && 0 <= n && n <= size_ - start);
    return SeriesView(data_ + start, n);
  }

  /**
   * @brief A view of the last `n` values.
   * @pre `0 <= n <= size()` (asserted; undefined behaviour under `NDEBUG`).
   * @param n The number of values.
   * @return A view of the last `n` values.
   */
  SeriesView tail(Index n) const {
    assert(0 <= n && n <= size_);
    return SeriesView(data_ + (size_ - n), n);
  }

private:
  const Scalar* data_;
  Index size_;
};

/**
 * @brief A dense, column-major matrix of `Scalar` that owns its values.
 *
 * The shapes are fixed by fixed (both positive, no heap), `dynamic` by 1 (`Vector`) and `dynamic` by `dynamic`
 * (`Matrix`).
 * Entry `(row, col)` is at `data()[row + col * rows()]`.
 * Copies are deep, and a copy assignment that fails leaves the target unchanged.
 * Moving a `Matrix` or a `Vector` leaves the source empty; moving a fixed matrix copies it.
 * For linear algebra, map it with the layout spelled out:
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
  /** @brief Makes a `0 x 0` `Matrix`, a `0 x 1` `Vector`, or a fixed matrix with unspecified values. */
  ColMajorMatrix() = default;

  /**
   * @brief Makes a `Vector` of `size` unspecified values.
   *
   * @param size The number of entries.
   * @throws std::invalid_argument If `size` is negative.
   * @throws std::length_error If `size` is above the most elements an allocation can hold.
   * @throws std::bad_alloc If the allocation fails.
   */
  explicit ColMajorMatrix(Index size) : storage_(size, 1) {
    static_assert(Cols == 1, "ColMajorMatrix(size) is only for a Vector");
  }

  /**
   * @brief Makes a `Matrix` filled with `value`.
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
    static_assert(Cols == dynamic, "Constant(rows, cols, value) is only for a Matrix");
    ColMajorMatrix result;
    result.storage_ = Storage(rows, cols);
    std::fill_n(result.data(), result.size(), value);
    return result;
  }

  /**
   * @brief Makes a `Vector` filled with `value`.
   *
   * @param size The number of entries.
   * @param value The value of every entry.
   * @return A vector of `size` entries.
   * @throws std::invalid_argument If `size` is negative.
   * @throws std::length_error If `size` is above the most elements an allocation can hold.
   * @throws std::bad_alloc If the allocation fails.
   */
  static ColMajorMatrix Constant(Index size, Scalar value) {
    ColMajorMatrix result(size);
    std::fill_n(result.data(), size, value);
    return result;
  }

  /**
   * @brief Makes a fixed matrix filled with `value`.
   *
   * @param value The value of every entry.
   * @return The matrix.
   */
  static ColMajorMatrix Constant(Scalar value) {
    ColMajorMatrix result;
    result.storage_.values_.fill(value);
    return result;
  }

  /**
   * @brief The number of rows.
   * @return The number of rows.
   */
  Index rows() const noexcept {
    return storage_.rows();
  }

  /**
   * @brief The number of columns.
   * @return The number of columns.
   */
  Index cols() const noexcept {
    return storage_.cols();
  }

  /**
   * @brief The number of entries.
   * @return `rows() * cols()`.
   */
  Index size() const noexcept {
    return rows() * cols();
  }

  /**
   * @brief The values, writable.
   * @return The values, column after column; null when `size()` is `0`.
   */
  Scalar* data() noexcept {
    return storage_.data();
  }

  /**
   * @brief The values, read-only.
   * @return The values, column after column; null when `size()` is `0`.
   */
  const Scalar* data() const noexcept {
    return storage_.data();
  }

  /**
   * @brief Entry `(row, col)`, writable.
   * @pre `0 <= row < rows()` and `0 <= col < cols()` (asserted; undefined behaviour under `NDEBUG`).
   * @param row The row.
   * @param col The column.
   * @return Entry `(row, col)`.
   */
  Scalar& operator()(Index row, Index col) {
    assert(0 <= row && row < rows() && 0 <= col && col < cols());
    return data()[row + col * rows()];
  }

  /**
   * @brief Entry `(row, col)`, read-only.
   * @pre `0 <= row < rows()` and `0 <= col < cols()` (asserted; undefined behaviour under `NDEBUG`).
   * @param row The row.
   * @param col The column.
   * @return Entry `(row, col)`.
   */
  const Scalar& operator()(Index row, Index col) const {
    assert(0 <= row && row < rows() && 0 <= col && col < cols());
    return data()[row + col * rows()];
  }

  /**
   * @brief Entry `i` of a one-column matrix.
   *
   * @pre `0 <= i < size()` (asserted; undefined behaviour under `NDEBUG`).
   * @param i The index.
   * @return Entry `i`.
   */
  Scalar& operator[](Index i) {
    static_assert(Cols == 1, "operator[] is only for a one-column matrix");
    assert(0 <= i && i < size());
    return data()[i];
  }

  /**
   * @brief Entry `i` of a one-column matrix.
   *
   * @pre `0 <= i < size()` (asserted; undefined behaviour under `NDEBUG`).
   * @param i The index.
   * @return Entry `i`.
   */
  const Scalar& operator[](Index i) const {
    static_assert(Cols == 1, "operator[] is only for a one-column matrix");
    assert(0 <= i && i < size());
    return data()[i];
  }

  /**
   * @brief A view of column `c`, without a copy; not on a temporary matrix.
   *
   * @pre `0 <= c < cols()` (asserted; undefined behaviour under `NDEBUG`).
   * @param c The column.
   * @return A view of the column's `rows()` values.
   */
  SeriesView col(Index c) const& {
    assert(0 <= c && c < cols());
    return SeriesView(data() + c * rows(), rows());
  }

  /** @brief Deleted: a view of a temporary matrix would dangle. */
  SeriesView col(Index c) const&& = delete;

  /**
   * @brief Resizes a `Vector`.
   *
   * To another size, the values become unspecified and views of the vector are invalidated; to the same size,
   * nothing changes, and views stay valid.
   * Resizing to `0` releases the buffer.
   * If it throws, the vector is unchanged.
   *
   * @param size The new number of entries.
   * @throws std::invalid_argument If `size` is negative.
   * @throws std::length_error If `size` is above the most elements an allocation can hold.
   * @throws std::bad_alloc If the allocation fails.
   */
  void resize(Index size) {
    if (size != rows()) {
      *this = ColMajorMatrix(size);
    }
  }

private:
  using Storage = dense_detail::Storage<Rows, Cols>;

  Storage storage_;
};

/** @brief A dense matrix sized at run time. */
using Matrix = ColMajorMatrix<dynamic, dynamic>;

/** @brief A dense column vector sized at run time. */
using Vector = ColMajorMatrix<dynamic, 1>;

} // namespace dense_detail

} // namespace math
} // namespace algotradelib
