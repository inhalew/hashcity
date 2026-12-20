#pragma once
#include <atomic>
#include <rex/chrono/clock.h>
#include <type_traits>
#include <utility>
#include "native_cpu_profile.h"

namespace rex::graphics::gta4_native::profile {
inline thread_local CpuRecorder* current_cpu_recorder = nullptr;
inline std::atomic<uint32_t> active_cpu_recorders{0};
inline uint64_t CpuTick() {
  return rex::chrono::Clock::QueryHostTickCount();
}
#if defined(__clang__) || defined(__GNUC__)
#define GTA4_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define GTA4_ALWAYS_INLINE inline
#endif

class CpuScope {
 public:
  GTA4_ALWAYS_INLINE explicit CpuScope(CpuOp op) {
    if (active_cpu_recorders.load(std::memory_order_relaxed) == 0) [[likely]] return;
    owner_ = current_cpu_recorder;
    if (owner_ && owner_->active()) [[unlikely]]
      token_ = owner_->Enter(op, CpuTick());
  }
  GTA4_ALWAYS_INLINE ~CpuScope() { End(); }
  GTA4_ALWAYS_INLINE void End() {
    if (token_) [[unlikely]] {
      owner_->Leave(token_, CpuTick());
      token_ = {};
    }
  }
  CpuScope(const CpuScope&) = delete;
  CpuScope& operator=(const CpuScope&) = delete;

 private:
  CpuRecorder* owner_ = nullptr;
  CpuRecorder::Token token_{};
};
class CpuPhaseScope {
 public:
  explicit CpuPhaseScope(CpuPhase phase) {
    if (active_cpu_recorders.load(std::memory_order_relaxed) == 0) [[likely]] return;
    owner_ = current_cpu_recorder;
    if (owner_) [[unlikely]]
      prior_ = owner_->SetPhase(phase);
  }
  ~CpuPhaseScope() {
    if (owner_) [[unlikely]]
      owner_->SetPhase(prior_);
  }
  CpuPhaseScope(const CpuPhaseScope&) = delete;
  CpuPhaseScope& operator=(const CpuPhaseScope&) = delete;
  void Set(CpuPhase phase) {
    if (owner_) [[unlikely]]
      owner_->SetPhase(phase);
  }

 private:
  CpuRecorder* owner_ = nullptr;
  CpuPhase prior_ = CpuPhase::kPublish;
};
class CpuContextScope {
 public:
  explicit CpuContextScope(CpuContext context) {
    if (active_cpu_recorders.load(std::memory_order_relaxed) == 0) [[likely]] return;
    owner_ = current_cpu_recorder && current_cpu_recorder->active() ? current_cpu_recorder : nullptr;
    if (owner_)
      prior_ = owner_->SetContext(context);
  }
  // Builds the context only while a capture is running: per-command contexts
  // otherwise chase pipeline and shader pointers for nothing.
  template <typename MakeContext,
            typename = std::enable_if_t<std::is_invocable_r_v<CpuContext, MakeContext&>>>
  explicit CpuContextScope(MakeContext&& make) {
    if (active_cpu_recorders.load(std::memory_order_relaxed) == 0) [[likely]] return;
    owner_ = current_cpu_recorder && current_cpu_recorder->active() ? current_cpu_recorder : nullptr;
    if (owner_)
      prior_ = owner_->SetContext(make());
  }
  ~CpuContextScope() {
    if (owner_)
      owner_->SetContext(prior_);
  }
  CpuContextScope(const CpuContextScope&) = delete;
  CpuContextScope& operator=(const CpuContextScope&) = delete;

 private:
  CpuRecorder* owner_ = nullptr;
  CpuContext prior_{};
};
class CpuRecorderBinding {
 public:
  explicit CpuRecorderBinding(CpuRecorder* recorder) : prior_(current_cpu_recorder) {
    current_cpu_recorder = recorder;
    if (recorder != nullptr) {
      active_cpu_recorders.fetch_add(1, std::memory_order_relaxed);
      bound_ = recorder;
    }
  }
  ~CpuRecorderBinding() {
    if (bound_ != nullptr) {
      active_cpu_recorders.fetch_sub(1, std::memory_order_relaxed);
    }
    current_cpu_recorder = prior_;
  }
  CpuRecorderBinding(const CpuRecorderBinding&) = delete;
  CpuRecorderBinding& operator=(const CpuRecorderBinding&) = delete;

 private:
  CpuRecorder* prior_;
  CpuRecorder* bound_ = nullptr;
};
template <typename Fn>
decltype(auto) CpuCall(CpuOp op, Fn&& fn) {
  CpuScope scope(op);
  return std::forward<Fn>(fn)();
}
inline uint64_t CalibrateCpuClock() {
  uint64_t best = UINT64_MAX;
  for (unsigned i = 0; i < 256; ++i) {
    auto a = CpuTick();
    auto b = CpuTick();
    if (b >= a)
      best = std::min(best, b - a);
  }
  return best == UINT64_MAX ? 0 : best;
}
}  // namespace rex::graphics::gta4_native::profile
