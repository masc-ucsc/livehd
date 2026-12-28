// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#pragma once

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstddef>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "bench.hpp"

namespace livehd {

// Every worker this header starts gets this stack. Darwin's default for a
// SECONDARY thread is 512 KiB (the main thread gets 8 MiB), and LiveHD's
// recursive graph walks -- and ABC's own recursive DFS/mapping helpers -- blow
// straight through that in -c dbg (the CVA6 `Bus error: 10`, 2026-08-21).
inline constexpr size_t kWorkerStackBytes = 8U * 1024U * 1024U;

namespace worker_pool_detail {

struct Worker_args {
  const std::function<void(size_t)>* work = nullptr;
  std::exception_ptr* error = nullptr;
  size_t index = 0;
  // `lhd --bench`: the region open where the workers were started (nullptr
  // while nothing is recorded). Each worker shows as a slice of that name on
  // its own track.
  const char* bench_label = nullptr;
};

inline void* run_worker(void* opaque) noexcept {
  auto* args = static_cast<Worker_args*>(opaque);
  bench::Scope bench_scope;
  if (args->bench_label != nullptr) {
    bench_scope.begin("worker", args->bench_label);
  }
  try {
    (*args->work)(args->index);
  } catch (...) {
    *args->error = std::current_exception();
  }
  return nullptr;
}

inline void* run_task(void* opaque) noexcept {
  std::unique_ptr<std::packaged_task<void()>> task(static_cast<std::packaged_task<void()>*>(opaque));
  (*task)();  // packaged_task parks any exception in the future
  return nullptr;
}

// pthread_attr_t carrying kWorkerStackBytes; throws like the pool below does.
class Worker_attr {
public:
  Worker_attr() {
    int rc = pthread_attr_init(&attr_);
    if (rc != 0) {
      throw std::system_error(rc, std::generic_category(), "pthread_attr_init");
    }
    rc = pthread_attr_setstacksize(&attr_, std::max(kWorkerStackBytes, static_cast<size_t>(PTHREAD_STACK_MIN)));
    if (rc != 0) {
      pthread_attr_destroy(&attr_);
      throw std::system_error(rc, std::generic_category(), "pthread_attr_setstacksize");
    }
  }
  Worker_attr(const Worker_attr&) = delete;
  Worker_attr& operator=(const Worker_attr&) = delete;
  ~Worker_attr() { pthread_attr_destroy(&attr_); }

  [[nodiscard]] const pthread_attr_t* get() const { return &attr_; }

private:
  pthread_attr_t attr_{};
};

}  // namespace worker_pool_detail

// ONE big-stack worker, launched and joined individually — the shape a dynamic
// scheduler needs (run_workers below is fork/join over a fixed count). Same
// kWorkerStackBytes rationale; `std::async`/`std::thread` would hand the job
// Darwin's 512 KiB default instead.
class Async_worker {
public:
  Async_worker() = default;
  Async_worker(const Async_worker&) = delete;
  Async_worker& operator=(const Async_worker&) = delete;
  ~Async_worker() { join(); }

  // Starts `work` on a fresh thread. Throws (leaving the worker idle) when the
  // thread cannot be created; the work's own exception surfaces from get().
  template <typename Work>
  void start(Work&& work) {
    auto task = std::make_unique<std::packaged_task<void()>>([bench_label = bench::worker_label(), job = std::forward<Work>(work)]() mutable {
      bench::Scope bench_scope;
      if (bench_label != nullptr) {
        bench_scope.begin("worker", bench_label);
      }
      job();
    });
    auto fut = task->get_future();

    const worker_pool_detail::Worker_attr attr;
    pthread_t thread{};
    const int rc = pthread_create(&thread, attr.get(), worker_pool_detail::run_task, task.get());
    if (rc != 0) {
      throw std::system_error(rc, std::generic_category(), "pthread_create");
    }
    (void)task.release();  // run_task owns it now
    future_ = std::move(fut);
    thread_ = thread;
    running_ = true;
  }

  // True while a job is in flight (i.e. started and not yet joined).
  [[nodiscard]] bool valid() const { return running_; }
  // Non-blocking: has the job finished? (The thread may still be exiting.)
  [[nodiscard]] bool ready() const { return running_ && future_.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }
  // Join the thread and re-throw whatever the job threw. valid() then false.
  void get() {
    join();
    if (future_.valid()) {
      future_.get();
    }
  }
  // Join the thread, discarding any exception the job parked.
  void join() {
    if (!running_) {
      return;
    }
    pthread_join(thread_, nullptr);
    running_ = false;
  }

private:
  std::future<void> future_;
  pthread_t thread_{};
  bool running_ = false;
};

// Run exactly worker_count workers and join them before returning. pthreads are
// used instead of std::thread so recursive compiler walks get a predictable
// stack on platforms whose secondary-thread default is small.
template <typename Work>
void run_workers(size_t worker_count, Work&& work) {
  if (worker_count == 0) {
    return;
  }

  std::function<void(size_t)> callable(std::forward<Work>(work));
  std::vector<pthread_t> threads(worker_count);
  std::vector<std::exception_ptr> errors(worker_count);
  std::vector<worker_pool_detail::Worker_args> args(worker_count);

  const worker_pool_detail::Worker_attr attr;
  const char* bench_label = bench::worker_label();

  int rc = 0;
  size_t started = 0;
  for (; started < worker_count; ++started) {
    args[started] = {&callable, &errors[started], started, bench_label};
    rc = pthread_create(&threads[started], attr.get(), worker_pool_detail::run_worker, &args[started]);
    if (rc != 0) {
      break;
    }
  }

  for (size_t i = 0; i < started; ++i) {
    const int join_rc = pthread_join(threads[i], nullptr);
    if (rc == 0 && join_rc != 0) {
      rc = join_rc;
    }
  }
  if (rc != 0) {
    throw std::system_error(rc, std::generic_category(), "pthread worker pool");
  }
  for (const auto& error : errors) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
}

// Threads that stay between the turns of a loop. run_workers starts its threads and joins them, which costs more than
// a turn of a few microseconds. The calling thread works too.
class Worker_crew {
public:
  Worker_crew() = default;
  Worker_crew(const Worker_crew&) = delete;
  Worker_crew& operator=(const Worker_crew&) = delete;
  ~Worker_crew() {
    for (auto& helper : helpers_) {
      helper->work.store(&kStop, std::memory_order_release);
      helper->work.notify_one();
    }
  }

  // Call work(i) once for each i < count, each on a thread of its own, and wait for them. Threads start the first time
  // that a turn needs them. The error of the lowest index surfaces.
  void run(size_t count, const std::function<void(size_t)>& work) {
    if (count == 0) {
      return;
    }
    while (helpers_.size() + 1 < count) {
      auto helper = std::make_unique<Helper>();
      helper->thread.start([this, state = helper.get(), index = helpers_.size() + 1] { serve(*state, index); });
      helpers_.push_back(std::move(helper));
    }
    std::vector<std::exception_ptr> errors(count);
    errors_ = &errors;
    left_.store(count - 1, std::memory_order_relaxed);
    for (size_t i = 1; i < count; ++i) {
      helpers_[i - 1]->work.store(&work, std::memory_order_release);
      helpers_[i - 1]->work.notify_one();
    }
    try {
      work(0);
    } catch (...) {
      errors[0] = std::current_exception();
    }
    for (size_t left = 0; (left = left_.load(std::memory_order_acquire)) != 0;) {
      left_.wait(left, std::memory_order_acquire);
    }
    for (const auto& error : errors) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
  }

private:
  using Work = std::function<void(size_t)>;
  static inline const Work kStop;
  struct alignas(64) Helper {
    std::atomic<const Work*> work{nullptr};  // of this turn; null: wait
    Async_worker thread;                     // joins before `work` goes away
  };

  void serve(Helper& helper, size_t index) {
    for (;;) {
      const Work* work = nullptr;
      while ((work = helper.work.load(std::memory_order_acquire)) == nullptr) {
        helper.work.wait(nullptr, std::memory_order_acquire);
      }
      if (work == &kStop) {
        return;
      }
      helper.work.store(nullptr, std::memory_order_relaxed);
      try {
        (*work)(index);
      } catch (...) {
        (*errors_)[index] = std::current_exception();
      }
      if (left_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        left_.notify_one();
      }
    }
  }

  std::vector<std::exception_ptr>* errors_ = nullptr;
  std::atomic<size_t> left_{0};
  std::vector<std::unique_ptr<Helper>> helpers_;
};

// Claim indices dynamically. Keep one scratch context per worker, stop
// claiming work after a failure, and report errors in original index order.
template <class Make_worker>
void parallel_for_each(size_t count, size_t worker_count, Make_worker make_worker) {
  if (worker_count <= 1) {
    auto work = make_worker();
    for (size_t i = 0; i < count; ++i) {
      work(i);
    }
    return;
  }
  std::atomic<size_t> next{0};
  std::atomic<bool> failed{false};
  std::vector<std::exception_ptr> errors(count);
  run_workers(worker_count, [&](size_t) {
    auto work = make_worker();
    while (!failed.load(std::memory_order_relaxed)) {
      const auto i = next.fetch_add(1, std::memory_order_relaxed);
      if (i >= count) {
        break;
      }
      try {
        work(i);
      } catch (...) {
        errors[i] = std::current_exception();
        failed.store(true, std::memory_order_relaxed);
      }
    }
  });
  for (const auto& error : errors) {
    if (error) {
      std::rethrow_exception(error);
    }
  }
}

}  // namespace livehd
