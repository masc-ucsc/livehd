// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <atomic>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

namespace livehd {

// A vector that its copies share until one of them changes it.
//
// It stands where a large list is part of a value that is copied far more often than the list changes: each trial of the
// placer copies the floorplan, and the power grid in it can have millions of wires that no trial edits.
//
// It reads like a const std::vector and converts to one. What changes the list as a whole has the usual names. The
// elements change through edit() only, so a loop that just reads can't copy the list by accident.
//
// As for a std::vector, no thread may change an object while another one uses it. Copies are independent of each other.
template <class T>
class Shared_list {
public:
  using value_type = T;
  using size_type = size_t;
  using const_reference = const T&;
  using const_iterator = typename std::vector<T>::const_iterator;
  using iterator = const_iterator;

  Shared_list() = default;
  Shared_list(std::initializer_list<T> items) : Shared_list(std::vector<T>(items)) {}
  Shared_list(std::vector<T> items)  // NOLINT(google-explicit-constructor)
      : items_(items.empty() ? nullptr : std::make_shared<std::vector<T>>(std::move(items))) {}

  [[nodiscard]] const std::vector<T>& get() const noexcept { return items_ ? *items_ : none_; }
  operator const std::vector<T>&() const noexcept { return get(); }  // NOLINT(google-explicit-constructor)

  [[nodiscard]] bool empty() const noexcept { return get().empty(); }
  [[nodiscard]] size_t size() const noexcept { return get().size(); }
  [[nodiscard]] const T& operator[](size_t i) const { return get()[i]; }
  [[nodiscard]] const T& at(size_t i) const { return get().at(i); }
  [[nodiscard]] const T& front() const { return get().front(); }
  [[nodiscard]] const T& back() const { return get().back(); }
  [[nodiscard]] const_iterator begin() const noexcept { return get().begin(); }
  [[nodiscard]] const_iterator end() const noexcept { return get().end(); }

  // The list to change. The copies that shared it keep what they have.
  [[nodiscard]] std::vector<T>& edit() {
    if (!items_) {
      items_ = std::make_shared<std::vector<T>>();
    } else if (items_.use_count() == 1) {
      std::atomic_thread_fence(std::memory_order_acquire);  // after the last read of a copy that another thread released
    } else {
      items_ = std::make_shared<std::vector<T>>(*items_);
    }
    return *items_;
  }
  void push_back(T item) { edit().push_back(std::move(item)); }
  void reserve(size_t n) {
    if (n > size()) {
      edit().reserve(n);
    }
  }
  void clear() noexcept { items_.reset(); }

  // Whether both are one list, so that they are equal without a look at the elements.
  [[nodiscard]] bool shares(const Shared_list& other) const noexcept { return items_ == other.items_; }
  friend bool operator==(const Shared_list& a, const Shared_list& b) { return a.shares(b) || a.get() == b.get(); }
  friend bool operator==(const Shared_list& a, const std::vector<T>& b) { return a.get() == b; }

private:
  static inline const std::vector<T> none_{};
  std::shared_ptr<std::vector<T>> items_;
};

}  // namespace livehd
