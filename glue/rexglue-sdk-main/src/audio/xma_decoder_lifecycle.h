#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__ANDROID__)
#include <sys/resource.h>
#include <unistd.h>
#include <pthread.h>
#endif

extern "C" {
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
}

namespace rex::audio {

class XmaCodecPool {
 public:
  static XmaCodecPool& Get() {
    static XmaCodecPool pool;
    return pool;
  }

  void Warm(AVCodec* codec) {
    if (!codec) return;
    std::lock_guard lock(mutex_);
    codec_ = codec;
    active_ = true;
    stop_ = false;
    for (auto& bucket : buckets_) {
      while (bucket.free_list.size() < 3 && TotalPooledLocked() < kMaxTotalContexts) {
        AVCodecContext* ctx = OpenContext(codec, bucket.rate, bucket.channels);
        if (!ctx) break;
        bucket.free_list.push_back(ctx);
      }
    }
    if (!refill_thread_.joinable()) {
      refill_thread_ = std::thread([this] { RefillLoop(); });
    }
  }

  void Shutdown() {
    {
      std::lock_guard lock(mutex_);
      active_ = false;
      stop_ = true;
      codec_ = nullptr;
    }
    cv_.notify_all();
    if (refill_thread_.joinable()) {
      refill_thread_.join();
    }
    std::lock_guard lock(mutex_);
    for (auto& bucket : buckets_) {
      for (AVCodecContext* ctx : bucket.free_list) {
        avcodec_free_context(&ctx);
      }
      bucket.free_list.clear();
    }
  }

  AVCodecContext* Acquire(AVCodec* codec, int sample_rate, int channels) {
    {
      std::lock_guard lock(mutex_);
      if (active_ && codec == codec_) {
        for (auto& bucket : buckets_) {
          if (bucket.rate == sample_rate && bucket.channels == channels) {
            if (!bucket.free_list.empty()) {
              AVCodecContext* ctx = bucket.free_list.back();
              bucket.free_list.pop_back();
              if (bucket.free_list.size() < 2) {
                cv_.notify_one();
              }
              return ctx;
            }
            cv_.notify_one();
            break;
          }
        }
      }
    }
    return OpenContext(codec, sample_rate, channels);
  }

 private:
  static constexpr size_t kTargetPerBucket = 4;
  static constexpr size_t kMaxTotalContexts = 64;

  struct Bucket {
    int rate;
    int channels;
    std::vector<AVCodecContext*> free_list;
  };

  XmaCodecPool() = default;
  ~XmaCodecPool() { Shutdown(); }

  size_t TotalPooledLocked() const {
    size_t total = 0;
    for (const auto& bucket : buckets_) {
      total += bucket.free_list.size();
    }
    return total;
  }

  AVCodecContext* OpenContext(AVCodec* codec, int sample_rate, int channels) {
    if (!codec || sample_rate <= 0 || channels < 1 || channels > 2) return nullptr;
    std::lock_guard open_lock(open_mutex_);
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return nullptr;
    ctx->sample_rate = sample_rate;
    ctx->channels = channels;
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
      avcodec_free_context(&ctx);
      return nullptr;
    }
    return ctx;
  }

  void RefillLoop() {
#if defined(__ANDROID__)
    pthread_setname_np(pthread_self(), "XmaPoolRefill");
    setpriority(PRIO_PROCESS, gettid(), 5);
#endif
    for (;;) {
      AVCodec* codec = nullptr;
      int target_rate = 0;
      int target_channels = 0;
      {
        std::unique_lock lock(mutex_);
        auto needs_refill = [&]() -> bool {
          if (stop_) return true;
          if (!active_ || !codec_ || TotalPooledLocked() >= kMaxTotalContexts) return false;
          for (const auto& bucket : buckets_) {
            if (bucket.free_list.size() < kTargetPerBucket) return true;
          }
          return false;
        };
        cv_.wait(lock, needs_refill);
        if (stop_) return;
        codec = codec_;
        // Prioritize emptiest buckets first so active voices never miss.
        size_t best_size = kTargetPerBucket;
        for (const auto& bucket : buckets_) {
          if (bucket.free_list.size() < best_size) {
            best_size = bucket.free_list.size();
            target_rate = bucket.rate;
            target_channels = bucket.channels;
          }
        }
      }
      if (!codec || !target_rate) continue;
      AVCodecContext* ctx = OpenContext(codec, target_rate, target_channels);
      if (!ctx) {
        // Avoid 100% CPU spin if FFmpeg allocation fails (e.g., low memory).
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(100), [this]() { return stop_; });
        if (stop_) return;
        continue;
      }
      std::lock_guard lock(mutex_);
      if (!active_ || stop_ || TotalPooledLocked() >= kMaxTotalContexts) {
        avcodec_free_context(&ctx);
        continue;
      }
      bool stored = false;
      for (auto& bucket : buckets_) {
        if (bucket.rate == target_rate && bucket.channels == target_channels &&
            bucket.free_list.size() < kTargetPerBucket) {
          bucket.free_list.push_back(ctx);
          stored = true;
          break;
        }
      }
      if (!stored) {
        avcodec_free_context(&ctx);
      }
    }
  }

  std::mutex mutex_;
  std::mutex open_mutex_;
  std::condition_variable cv_;
  std::thread refill_thread_;
  AVCodec* codec_ = nullptr;
  bool active_ = false;
  bool stop_ = false;
  std::array<Bucket, 8> buckets_{{{48000, 1, {}},
                                  {48000, 2, {}},
                                  {44100, 1, {}},
                                  {44100, 2, {}},
                                  {32000, 1, {}},
                                  {32000, 2, {}},
                                  {24000, 1, {}},
                                  {24000, 2, {}}}};
};

inline void WarmXmaCodecPool(AVCodec* codec) { XmaCodecPool::Get().Warm(codec); }
inline void ShutdownXmaCodecPool() { XmaCodecPool::Get().Shutdown(); }

// Called under the owning XmaContext lock, never from the audio output callback.
// The bundled raw-frame XMA codec has no complete flush callback. An explicit
// guest context clear/release therefore requires a fresh codec, even when the
// next voice uses the same format. Buffer refills, pause/resume and loop wraps
// are stream continuations and must not set reset_pending.
//
// Returns 1 for a new decoder, 0 for continuation, or a negative FFmpeg error.
// A failed replacement keeps reset_pending set: the old stream cannot be used
// as a fallback. Construct before replacing so partial init cannot leak state.
inline int PrepareXmaDecoderForStream(AVCodec* codec, AVCodecContext*& current,
                                     AVFrame* frame, bool& reset_pending,
                                     int sample_rate, int channels) {
  if (!codec || !frame || sample_rate <= 0 || channels < 1 || channels > 2) {
    reset_pending = true;
    return AVERROR(EINVAL);
  }
  if (!reset_pending && current && avcodec_is_open(current) &&
      current->sample_rate == sample_rate && current->channels == channels) {
    return 0;
  }

  reset_pending = true;
  AVCodecContext* replacement = XmaCodecPool::Get().Acquire(codec, sample_rate, channels);
  if (!replacement) {
    return AVERROR(ENOMEM);
  }

  av_frame_unref(frame);
  avcodec_free_context(&current);
  current = replacement;
  reset_pending = false;
  return 1;
}

}  // namespace rex::audio
