#pragma once

/**
 * @file
 * @brief The dense types of the `math` module: `Matrix`, `Vector`, `SeriesView` and `Index`, with no backend.
 *
 * `Matrix` and `Vector` own their values, column-major; a `SeriesView` borrows contiguous values (a vector, or a
 * column of a matrix) and is valid only while they are.
 * They hold and index values; they have no arithmetic (no `.sum()`, `.mean()`, `.array()`, blocks or products).
 * Read a series as `view[i]`.
 * For linear algebra, map the buffer in Eigen with the layout spelled out, and include Eigen in the program:
 *
 * ```cpp
 * const Eigen::Map<const Eigen::Matrix<Scalar, Eigen::Dynamic, Eigen::Dynamic, Eigen::ColMajor>> x(
 *   m.data(), m.rows(), m.cols()
 * );
 * ```
 *
 * These types replace the Eigen aliases of earlier versions; `MatrixView`, `MutableSeriesView`, `Observed` and
 * `observed_parts` are gone, and `frame.values()` returns a `const Matrix&`, so bind it with `const auto&` to borrow.
 * Objects built against the earlier headers must be rebuilt.
 * Preconditions are checked by `ATL_ASSERT`; every translation unit must see the same `ATL_ASSERT` and the same
 * `NDEBUG`.
 */

#include "./scalar.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

#ifndef ATL_ASSERT
/**
 * @brief Checks a precondition of the dense types.
 *
 * `assert` by default; a program may define `ATL_ASSERT` before including the library, for example to throw from R
 * or Python bindings instead of aborting.
 */
#define ATL_ASSERT(condition) assert(condition)
#endif

namespace algotradelib {
namespace math {

/** @brief The signed type of sizes and indices (`std::ptrdiff_t`). */
using Index = std::ptrdiff_t;

/** @brief A size known only at run time, as a `ColMajorMatrix` template argument. */
inline constexpr Index dynamic = -1;

template <Index Rows, Index Cols>
class ColMajorMatrix;

namespace dense_detail {

// The most elements a matrix may hold, so that byte counts and pointer differences stay representable.
inline constexpr Index max_elements = (std::numeric_limits<Index>::max)() / static_cast<Index>(sizeof(Scalar));

} // namespace dense_detail

/**
 * @brief A read-only view of contiguous values: a pointer and a count.
 *
 * It owns nothing; pass it by value.
 * A view of a matrix is valid until the matrix is destroyed, assigned to (a self-copy included), moved from or resized
 * to another size.
 * A same-size `resize` and a self-move keep it valid, and writes through the matrix show in it.
 */
class SeriesView {
public:
  /**
   * @brief Views `size` values at `data`, which must stay alive while the view is read.
   *
   * @pre `size >= 0`, and `data` is not null if `size > 0`.
   * @param data The first value; may be null when `size` is `0`.
   * @param size The number of values.
   */
  SeriesView(const Scalar* data, Index size) : data_(data), size_(size) {
    ATL_ASSERT(size >= 0 && (data != nullptr || size == 0));
  }

  /**
   * @brief Views a `Vector` (implicit).
   *
   * A temporary passed to a function taking a view lives until the call ends.
   * A view stored from a temporary dangles after the statement: `SeriesView v = make_vector();`.
   *
   * @param vector The vector to view.
   */
  SeriesView(const ColMajorMatrix<dynamic, 1>& vector) noexcept;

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
   * @pre `0 <= i < size()`.
   * @param i The index.
   * @return Value `i`.
   */
  const Scalar& operator[](Index i) const {
    ATL_ASSERT(0 <= i && i < size_);
    return data_[i];
  }

  /**
   * @brief A view of the `n` values starting at `start`.
   * @pre `0 <= start <= size()` and `0 <= n <= size() - start`.
   * @param start The first value.
   * @param n The number of values.
   * @return A view of the `n` values in `[start, start + n)`.
   */
  SeriesView segment(Index start, Index n) const {
    ATL_ASSERT(0 <= start && start <= size_ && 0 <= n && n <= size_ - start);
    return SeriesView(data_ + start, n);
  }

  /**
   * @brief A view of the last `n` values.
   * @pre `0 <= n <= size()`.
   * @param n The number of values.
   * @return A view of the last `n` values.
   */
  SeriesView tail(Index n) const {
    ATL_ASSERT(0 <= n && n <= size_);
    return SeriesView(data_ + (size_ - n), n);
  }

private:
  const Scalar* data_;
  Index size_;
};

/**
 * @brief A dense, column-major matrix of `Scalar` that owns its values; use it as `Matrix` or `Vector`.
 *
 * Entry `(row, col)` is at `data()[row + col * rows()]`.
 * Copies are deep; a copy assignment, a self-copy included, makes a new buffer, and one that fails leaves the target
 * unchanged.
 * Moving from another matrix leaves it empty (`0 x 0` for a `Matrix`, `0 x 1` for a `Vector`); a self-move keeps the
 * buffer and the values.
 * For linear algebra, map it with the layout spelled out:
 *
 * ```cpp
 * Eigen::Map<const Eigen::Matrix<Scalar, Eigen::Dynamic, Eigen::Dynamic, Eigen::ColMajor>> m(
 *   x.data(), x.rows(), x.cols()
 * );
 * ```
 *
 * @tparam Rows `dynamic`.
 * @tparam Cols `dynamic` (`Matrix`) or `1` (`Vector`).
 */
template <Index Rows, Index Cols>
class ColMajorMatrix {
  static_assert(
    Rows == dynamic && (Cols == dynamic || Cols == 1),
    "ColMajorMatrix: the shapes are dynamic by dynamic (Matrix) and dynamic by 1 (Vector)"
  );

public:
  /** @brief Makes an empty matrix: `0 x 0` for a `Matrix`, `0 x 1` for a `Vector`. */
  ColMajorMatrix() = default;

  /**
   * @brief Makes a `Vector` of `size` zeros.
   *
   * @param size The number of entries.
   * @throws std::invalid_argument If `size` is negative.
   * @throws std::length_error If `size` is above the most elements an allocation can hold.
   * @throws std::bad_alloc If the allocation fails.
   */
  explicit ColMajorMatrix(Index size) : ColMajorMatrix(size, 1) {
    static_assert(Cols == 1, "ColMajorMatrix(size) is only for a Vector");
  }

  /**
   * @brief Copies the sizes and the values.
   *
   * @param other The matrix to copy.
   * @throws std::bad_alloc If the allocation fails.
   */
  ColMajorMatrix(const ColMajorMatrix& other) : ColMajorMatrix(other.rows_, other.cols_) {
    if (data_) {
      std::copy_n(other.data(), size(), data());
    }
  }

  /**
   * @brief Takes the buffer and the sizes, leaving `other` empty.
   *
   * @param other The matrix to move from.
   */
  ColMajorMatrix(ColMajorMatrix&& other) noexcept
  : data_(std::move(other.data_)),
    rows_(std::exchange(other.rows_, 0)),
    cols_(std::exchange(other.cols_, Cols == dynamic ? 0 : Cols)) {}

  /**
   * @brief Copy or move assignment.
   *
   * A copy is made before anything changes, so a failed copy (`std::bad_alloc`, thrown to the caller) leaves this
   * matrix unchanged.
   * A move from another matrix leaves that one empty; a self-move keeps the buffer and the values.
   * A self-copy keeps the shape and the values but replaces the buffer, so pointers and views into it are invalidated.
   *
   * @param other The copy of, or the matrix moved from, the right-hand side.
   * @return This matrix.
   */
  ColMajorMatrix& operator=(ColMajorMatrix other) noexcept {
    // `other` is built in the caller, so its copy may throw there; the moves below cannot.
    data_ = std::move(other.data_);
    rows_ = other.rows_;
    cols_ = other.cols_;
    return *this;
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
    ColMajorMatrix result(rows, cols);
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
    static_assert(Cols == 1, "Constant(size, value) is only for a Vector");
    ColMajorMatrix result(size, 1);
    std::fill_n(result.data(), size, value);
    return result;
  }

  /**
   * @brief The number of rows.
   * @return The number of rows.
   */
  Index rows() const noexcept {
    return rows_;
  }

  /**
   * @brief The number of columns.
   * @return The number of columns: `1` for a `Vector`.
   */
  Index cols() const noexcept {
    return cols_;
  }

  /**
   * @brief The number of entries.
   * @return `rows() * cols()`.
   */
  Index size() const noexcept {
    return rows_ * cols_;
  }

  /**
   * @brief The values, writable.
   * @return The values, column after column; null when `size()` is `0`.
   */
  Scalar* data() noexcept {
    return data_.get();
  }

  /**
   * @brief The values, read-only.
   * @return The values, column after column; null when `size()` is `0`.
   */
  const Scalar* data() const noexcept {
    return data_.get();
  }

  /**
   * @brief Entry `(row, col)`, writable.
   * @pre `0 <= row < rows()` and `0 <= col < cols()`.
   * @param row The row.
   * @param col The column.
   * @return Entry `(row, col)`.
   */
  Scalar& operator()(Index row, Index col) {
    ATL_ASSERT(0 <= row && row < rows_ && 0 <= col && col < cols_);
    return data()[row + col * rows_];
  }

  /**
   * @brief Entry `(row, col)`, read-only.
   * @pre `0 <= row < rows()` and `0 <= col < cols()`.
   * @param row The row.
   * @param col The column.
   * @return Entry `(row, col)`.
   */
  const Scalar& operator()(Index row, Index col) const {
    ATL_ASSERT(0 <= row && row < rows_ && 0 <= col && col < cols_);
    return data()[row + col * rows_];
  }

  /**
   * @brief Entry `i` of a `Vector`, writable.
   * @pre `0 <= i < size()`.
   * @param i The index.
   * @return Entry `i`.
   */
  Scalar& operator[](Index i) {
    static_assert(Cols == 1, "operator[] is only for a Vector");
    ATL_ASSERT(0 <= i && i < rows_);
    return data()[i];
  }

  /**
   * @brief Entry `i` of a `Vector`, read-only.
   * @pre `0 <= i < size()`.
   * @param i The index.
   * @return Entry `i`.
   */
  const Scalar& operator[](Index i) const {
    static_assert(Cols == 1, "operator[] is only for a Vector");
    ATL_ASSERT(0 <= i && i < rows_);
    return data()[i];
  }

  /**
   * @brief A view of column `c`, without a copy; not on a temporary matrix.
   *
   * @pre `0 <= c < cols()`.
   * @param c The column.
   * @return A view of the column's `rows()` values.
   */
  SeriesView col(Index c) const& {
    ATL_ASSERT(0 <= c && c < cols_);
    return SeriesView(data() + c * rows_, rows_);
  }

  /** @brief Deleted: a view of a temporary matrix would dangle. */
  SeriesView col(Index c) const&& = delete;

  /**
   * @brief Resizes a `Vector`.
   *
   * To another size, the values become zero and views of the vector are invalidated; to the same size, nothing
   * changes, and views stay valid.
   * Resizing to `0` releases the buffer.
   * If it throws, the vector is unchanged.
   *
   * @param size The new number of entries.
   * @throws std::invalid_argument If `size` is negative.
   * @throws std::length_error If `size` is above the most elements an allocation can hold.
   * @throws std::bad_alloc If the allocation fails.
   */
  void resize(Index size) {
    static_assert(Cols == 1, "resize(size) is only for a Vector");
    if (size != rows_) {
      *this = ColMajorMatrix(size);
    }
  }

private:
  // Checks the sizes before allocating; a matrix with no elements has no buffer.
  ColMajorMatrix(Index rows, Index cols) {
    if (rows < 0 || cols < 0) {
      throw std::invalid_argument("a matrix size must not be negative");
    }
    if (rows != 0 && cols > dense_detail::max_elements / rows) {
      throw std::length_error("a matrix size exceeds the most elements an allocation can hold");
    }
    if (rows != 0 && cols != 0) {
      data_ = std::make_unique<Scalar[]>(static_cast<std::size_t>(rows * cols));
    }
    rows_ = rows;
    cols_ = cols;
  }

  std::unique_ptr<Scalar[]> data_;
  Index rows_{0};
  Index cols_{Cols == dynamic ? 0 : Cols};
};

/** @brief A dense matrix sized at run time. */
using Matrix = ColMajorMatrix<dynamic, dynamic>;

/** @brief A dense column vector sized at run time. */
using Vector = ColMajorMatrix<dynamic, 1>;

inline SeriesView::SeriesView(const Vector& vector) noexcept : SeriesView(vector.data(), vector.rows()) {}

/**
 * @brief Makes a vector filled with `missing()`.
 *
 * @param count The number of entries.
 * @return A vector of `count` unobserved values.
 */
inline Vector unobserved(std::size_t count) {
  return Vector::Constant(static_cast<Index>(count), missing());
}

/**
 * @brief Makes a matrix filled with `missing()`.
 *
 * @param rows The number of rows.
 * @param columns The number of columns.
 * @return A `rows` by `columns` matrix of unobserved values.
 */
inline Matrix unobserved(std::size_t rows, std::size_t columns) {
  return Matrix::Constant(static_cast<Index>(rows), static_cast<Index>(columns), missing());
}

} // namespace math
} // namespace algotradelib
