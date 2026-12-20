#pragma once

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__ANDROID__)
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace rex::graphics::gta4_native {

// One compiler, with bounded admission including unconsumed results. Callers
// publish results on their owner thread. Stop joins the active driver call;
// shader modules, layouts, caches and the device must outlive this object.
template <typename Key, typename Result, typename Hash>
class NativePipelineCompiler {
 public:
  using Compile = std::function<Result()>;
  explicit NativePipelineCompiler(size_t capacity, std::function<void()> idle = {},
                                  size_t worker_count = 1)
      : capacity_(std::max<size_t>(capacity, 1)), idle_(std::move(idle)) {
    const size_t count = std::max<size_t>(worker_count, 1);
    threads_.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      threads_.emplace_back([this] { Run(); });
    }
  }
  ~NativePipelineCompiler() { Stop(); }
  NativePipelineCompiler(const NativePipelineCompiler&) = delete;
  NativePipelineCompiler& operator=(const NativePipelineCompiler&) = delete;

  bool Enqueue(const Key& key, Compile compile, bool demanded = false) {
    std::lock_guard lock(mutex_);
    if (stopping_) {
      return false;
    }
    if (jobs_.contains(key)) {
      return true;
    }
    if (jobs_.size() >= capacity_) {
      if (!demanded || queue_.empty()) {
        return false;
      }
      // Drop only an unstarted speculative recipe to admit an exact first use.
      auto victim = queue_.end();
      for (auto it = queue_.end(); it != queue_.begin();) {
        --it;
        auto j = jobs_.find(*it);
        if (j != jobs_.end() && !j->second->demanded) {
          victim = it;
          break;
        }
      }
      if (victim == queue_.end()) {
        return false;
      }
      jobs_.erase(*victim);
      queue_.erase(victim);
    }
    auto job = std::make_shared<Job>();
    job->compile = std::move(compile);
    job->demanded = demanded;
    jobs_.emplace(key, job);
    if (demanded) {
      queue_.push_front(key);
    } else {
      queue_.push_back(key);
    }
    changed_.notify_all();
    return true;
  }

  // Demand steals an unstarted queued job onto the caller thread immediately,
  // avoiding waiting behind speculative background compiles, or waits for an
  // in-flight worker job if it has already started.
  std::optional<Result> Take(const Key& key, bool wait) {
    std::unique_lock lock(mutex_);
    const auto found = jobs_.find(key);
    if (found == jobs_.end()) {
      return std::nullopt;
    }
    const auto job = found->second;
    if (wait && !job->result) {
      if (!job->started) {
        const auto queued = std::find(queue_.begin(), queue_.end(), key);
        if (queued != queue_.end()) {
          queue_.erase(queued);
          job->started = true;
          ++active_count_;
          Compile compile = std::move(job->compile);
          lock.unlock();
          Result stolen_result{};
          try {
            if (compile) stolen_result = compile();
          } catch (...) {
          }
          lock.lock();
          --active_count_;
          jobs_.erase(key);
          changed_.notify_all();
          return stolen_result;
        }
      }
      changed_.wait(lock, [&] { return job->result.has_value() || job->consumed || stopping_; });
    }
    if (!job->result || job->consumed) {
      return std::nullopt;
    }
    job->consumed = true;
    Result result = std::move(*job->result);
    job->result.reset();
    jobs_.erase(key);
    return result;
  }

  std::vector<std::pair<Key, Result>> TakeCompleted() {
    std::lock_guard lock(mutex_);
    std::vector<std::pair<Key, Result>> completed;
    for (auto it = jobs_.begin(); it != jobs_.end();) {
      if (it->second->result && !it->second->consumed) {
        it->second->consumed = true;
        completed.emplace_back(it->first, std::move(*it->second->result));
        it->second->result.reset();
        it = jobs_.erase(it);
      } else {
        ++it;
      }
    }
    return completed;
  }

  bool Contains(const Key& key) const {
    std::lock_guard lock(mutex_);
    return jobs_.contains(key);
  }
  void WaitUntilIdle() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this] { return active_count_ == 0 && queue_.empty(); });
  }
  size_t PendingOrActiveCount() const {
    std::lock_guard lock(mutex_);
    return active_count_ + queue_.size();
  }
  void Stop() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
      queue_.clear();
      changed_.notify_all();
    }
    for (std::thread& t : threads_) {
      if (t.joinable()) {
        t.join();
      }
    }
    threads_.clear();
  }

 private:
  struct Job {
    Compile compile;
    std::optional<Result> result;
    bool started = false;
    bool demanded = false;
    bool consumed = false;
  };
  void Run() {
#if defined(__ANDROID__)
    pthread_setname_np(pthread_self(), "GtaPipeComp");
    setpriority(PRIO_PROCESS, gettid(), 10);
#endif
    std::unique_lock lock(mutex_);
    for (;;) {
      changed_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (stopping_) {
        return;
      }
      const Key key = queue_.front();
      queue_.pop_front();
      const auto job = jobs_.at(key);
      job->started = true;
      ++active_count_;
      lock.unlock();
      Result result{};
      try {
        result = job->compile();
      } catch (...) {
        // Allocation/cache I/O failure is an unsuccessful job, never process
        // termination on a background thread. The owner retains exact fallback.
      }
      lock.lock();
      job->result = std::move(result);
      job->compile = {};
      --active_count_;
      changed_.notify_all();
      if (!stopping_ && active_count_ == 0 && queue_.empty() && idle_) {
        ++active_count_;
        lock.unlock();
        try {
          idle_();
        } catch (...) {
        }
        lock.lock();
        --active_count_;
        changed_.notify_all();
      }
    }
  }

  const size_t capacity_;
  std::function<void()> idle_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  bool stopping_ = false;
  size_t active_count_ = 0;
  std::deque<Key> queue_;
  std::unordered_map<Key, std::shared_ptr<Job>, Hash> jobs_;
  std::vector<std::thread> threads_;
};

}  // namespace rex::graphics::gta4_native
