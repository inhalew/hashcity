/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <string>

#include <rex/assert.h>
#include <rex/audio/conversion.h>
#include <rex/audio/flags.h>
#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/perf/counter.h>
#include <SDL3/SDL.h>

REXCVAR_DEFINE_BOOL(audio_mute, false, "Audio", "Mute audio output");
REXCVAR_DEFINE_BOOL(audio_low_latency, false, "Audio",
                    "Android: open AAudio in low-latency (MMAP) mode. Its buffer is a couple of "
                    "2 ms bursts, so any scheduling hiccup becomes a gap; the normal mode buffers "
                    "tens of milliseconds")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::audio::sdl {

namespace {

std::atomic<uint64_t> g_audio_underrun_blocks{0};
std::atomic<uint64_t> g_audio_filled_blocks{0};

struct SDLSubsystemResult {
  bool success = false;
  std::string error;
};

void SDLCALL InitializeAudioSubsystem(void* userdata) {
  auto* result = static_cast<SDLSubsystemResult*>(userdata);
  result->success = SDL_InitSubSystem(SDL_INIT_AUDIO);
  if (!result->success) {
    result->error = SDL_GetError();
  }
}

void SDLCALL ShutdownAudioSubsystem(void*) {
  SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

}  // namespace

uint64_t GetAudioUnderrunBlockCount() {
  return g_audio_underrun_blocks.load(std::memory_order_relaxed);
}

uint64_t GetAudioFilledBlockCount() {
  return g_audio_filled_blocks.load(std::memory_order_relaxed);
}

void ResetAudioBlockCounters() {
  g_audio_underrun_blocks.store(0, std::memory_order_relaxed);
  g_audio_filled_blocks.store(0, std::memory_order_relaxed);
}

SDLAudioDriver::SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
    : AudioDriver(memory), semaphore_(semaphore) {}

SDLAudioDriver::~SDLAudioDriver() {
  Shutdown();
}

bool SDLAudioDriver::Initialize() {
  // Prevent SDL from interfering with timer resolution (causes FPS drops)
  SDL_SetHintWithPriority(SDL_HINT_TIMER_RESOLUTION, "0", SDL_HINT_OVERRIDE);

  // Set audio category for proper OS audio handling
  SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
  SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, REXCVAR_GET(audio_low_latency) ? "1" : "0");

  // Set app name for audio device identification
  SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, "rexglue");

  ring_storage_ = std::make_unique<float[]>(kRingCapacity * frame_samples_);
  write_index_.store(0, std::memory_order_relaxed);
  read_index_.store(0, std::memory_order_relaxed);
  last_samples_.fill(0.0f);
  in_underrun_ = false;

  SDLSubsystemResult subsystem_result;
  if (SDL_IsMainThread()) {
    InitializeAudioSubsystem(&subsystem_result);
  } else if (!SDL_RunOnMainThread(InitializeAudioSubsystem, &subsystem_result, true)) {
    REXAPU_ERROR(
        "SDL_RunOnMainThread() for audio initialization failed: {}; using paced silent "
        "fallback",
        SDL_GetError());
    silent_fallback_ = true;
    return true;
  }
  if (!subsystem_result.success) {
    REXAPU_ERROR("SDL_InitSubSystem(SDL_INIT_AUDIO) failed: {}; using paced silent fallback",
                 subsystem_result.error);
    silent_fallback_ = true;
    return true;
  }
  sdl_initialized_ = true;

  SDL_AudioSpec desired_spec = {};
  SDL_AudioSpec obtained_spec = {};
  SDL_AudioSpec preferred_spec = {};
  desired_spec.freq = frame_frequency_;
  desired_spec.format = SDL_AUDIO_F32LE;
  if (SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &preferred_spec, nullptr)) {
    const char* dev_name = SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    REXAPU_INFO("Default playback device '{}' prefers {} Hz, {} channels, format {}",
                dev_name ? dev_name : "unknown", preferred_spec.freq,
                preferred_spec.channels, uint32_t(preferred_spec.format));
  } else {
    REXAPU_WARN("SDL_GetAudioDeviceFormat() before open failed: {}", SDL_GetError());
  }

  // The callback can provide either the guest's six channels or its existing
  // stereo downmix. Select stereo before opening stereo-only devices so
  // CoreAudio never has to start an unsupported six-channel queue merely to
  // discover the physical layout.
  const bool prefer_stereo = preferred_spec.channels > 0 && preferred_spec.channels < 6;
  desired_spec.channels = prefer_stereo ? 2 : frame_channels_;
  sdl_device_channels_ = desired_spec.channels;
  sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                          SDLCallback, this);
  if (!sdl_stream_) {
    if (desired_spec.channels != 2) {
      REXAPU_WARN("SDL_OpenAudioDeviceStream() for {} channels failed: {}; retrying stereo",
                  desired_spec.channels, SDL_GetError());
      desired_spec.channels = 2;
      sdl_device_channels_ = 2;
      sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                              SDLCallback, this);
    }
    if (!sdl_stream_) {
      REXAPU_ERROR(
          "SDL_OpenAudioDeviceStream() stereo fallback failed: {}; using paced silent "
          "fallback",
          SDL_GetError());
      silent_fallback_ = true;
      return true;
    }
  }

  SDL_AudioDeviceID sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
  if (!sdl_device) {
    REXAPU_ERROR("SDL_GetAudioStreamDevice() failed: {}; using paced silent fallback",
                 SDL_GetError());
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    silent_fallback_ = true;
    return true;
  }

  if (!SDL_GetAudioDeviceFormat(sdl_device, &obtained_spec, NULL)) {
    REXAPU_WARN("SDL_GetAudioDeviceFormat() failed: {}", SDL_GetError());
    obtained_spec = desired_spec;
  }

  REXAPU_INFO(
      "Opened playback stream with {} input channels; device is {} Hz, {} channels, "
      "format {}",
      desired_spec.channels, obtained_spec.freq, obtained_spec.channels,
      uint32_t(obtained_spec.format));

  if (!SDL_ResumeAudioStreamDevice(sdl_stream_)) {
    REXAPU_ERROR("SDL_ResumeAudioStreamDevice() failed: {}; using paced silent fallback",
                 SDL_GetError());
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    silent_fallback_ = true;
    return true;
  }

  return true;
}

void SDLAudioDriver::SubmitFrame(uint32_t frame_ptr) {
  if (silent_fallback_) {
    rex::thread::Sleep(std::chrono::microseconds(silent_frame_duration_microseconds_));
    const bool released = semaphore_->Release(1, nullptr);
    assert_true(released);
    return;
  }

  const auto input_frame = memory_->TranslateVirtual<float*>(frame_ptr);
  const uint32_t w = write_index_.load(std::memory_order_relaxed);
  const uint32_t r = read_index_.load(std::memory_order_acquire);
  const uint32_t depth = w - r;
  if (depth >= kRingCapacity || !ring_storage_) {
    static std::atomic<bool> overflow_logged{false};
    if (!overflow_logged.exchange(true, std::memory_order_relaxed)) {
      REXAPU_WARN("SDLAudioDriver: ring buffer full (depth={}), dropping frame", depth);
    }
    const bool released = semaphore_->Release(1, nullptr);
    assert_true(released);
    return;
  }

  float* slot = &ring_storage_[size_t(w & kRingMask) * frame_samples_];
  std::memcpy(slot, input_frame, frame_size_);

  static std::atomic<uint32_t> sdl_submit_count{0};
  if (sdl_submit_count.fetch_add(1, std::memory_order_relaxed) < 10) {
    REXAPU_DEBUG("SDLAudioDriver::SubmitFrame: frame_ptr={:08X} queued_count={}", frame_ptr,
                 depth + 1);
  }

  write_index_.store(w + 1, std::memory_order_release);
  PROFILE_BUFFER_QUEUE_DEPTH(static_cast<int64_t>(depth + 1));
}

void SDLAudioDriver::Pause() {
  if (!sdl_stream_) {
    FlushQueuedFrames();
    return;
  }
  if (!SDL_PauseAudioStreamDevice(sdl_stream_)) {
    REXAPU_WARN("SDL_PauseAudioStreamDevice() failed: {}", SDL_GetError());
  }
  Flush();
}

void SDLAudioDriver::Resume() {
  if (sdl_stream_ && !SDL_ResumeAudioStreamDevice(sdl_stream_)) {
    REXAPU_WARN("SDL_ResumeAudioStreamDevice() failed: {}", SDL_GetError());
  }
}

void SDLAudioDriver::Flush() {
  if (!sdl_stream_) {
    FlushQueuedFrames();
    return;
  }
  if (!SDL_LockAudioStream(sdl_stream_)) {
    REXAPU_WARN("SDL_LockAudioStream() failed while flushing: {}", SDL_GetError());
    return;
  }
  FlushQueuedFrames();
  if (!SDL_ClearAudioStream(sdl_stream_)) {
    REXAPU_WARN("SDL_ClearAudioStream() failed: {}", SDL_GetError());
  }
  SDL_UnlockAudioStream(sdl_stream_);
}

void SDLAudioDriver::FlushQueuedFrames() {
  read_index_.store(write_index_.load(std::memory_order_acquire), std::memory_order_release);
  last_samples_.fill(0.0f);
  in_underrun_ = false;
}

void SDLAudioDriver::Shutdown() {
  silent_fallback_ = false;
  if (sdl_stream_) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
  }
  if (sdl_initialized_) {
    if (SDL_IsMainThread()) {
      ShutdownAudioSubsystem(nullptr);
    } else if (!SDL_RunOnMainThread(ShutdownAudioSubsystem, nullptr, true)) {
      REXAPU_ERROR("SDL_RunOnMainThread() for audio shutdown failed: {}", SDL_GetError());
    }
    sdl_initialized_ = false;
  }
  read_index_.store(write_index_.load(std::memory_order_relaxed), std::memory_order_relaxed);
  ring_storage_.reset();
}

void SDLAudioDriver::SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                 [[maybe_unused]] int total_amount) {
  SCOPE_profile_cpu_f("apu");
  if (!userdata || !stream) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback called with nullptr.");
    return;
  }
  const auto driver = static_cast<SDLAudioDriver*>(userdata);
  const uint8_t out_channels = std::max<uint8_t>(driver->sdl_device_channels_, 1);
  const int sample_count = static_cast<int>(channel_samples_ * out_channels);
  const int len = static_cast<int>(sizeof(float) * sample_count);
  float* data = SDL_stack_alloc(float, sample_count);
  if (!data) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback failed to allocate {} samples", sample_count);
    return;
  }
  // Gaps (no guest frame ready, silence played) counted and logged every
  // 10 s with the queue depth, so stutter reports can tell a starved guest
  // producer from an output-side problem.
  static std::atomic<uint32_t> silent_fills{0};
  static std::atomic<uint32_t> filled{0};
  static std::atomic<int64_t> next_report_ms{
      std::chrono::duration_cast<std::chrono::milliseconds>(
          (std::chrono::steady_clock::now() + std::chrono::seconds(10)).time_since_epoch())
          .count()};
  constexpr int kFadeFrames = 64;
  while (additional_amount > 0) {
    const uint32_t r = driver->read_index_.load(std::memory_order_relaxed);
    const uint32_t w = driver->write_index_.load(std::memory_order_acquire);
    const uint32_t queued = w - r;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    int64_t due_ms = next_report_ms.load(std::memory_order_relaxed);
    if (now_ms >= due_ms &&
        next_report_ms.compare_exchange_strong(due_ms, now_ms + 10000,
                                               std::memory_order_relaxed)) {
      const uint32_t s = silent_fills.exchange(0, std::memory_order_relaxed);
      const uint32_t f = filled.exchange(0, std::memory_order_relaxed);
      if (s) {
        REXAPU_WARN("audio: {} of {} blocks were silence (no guest frame ready), {} queued", s,
                    s + f, queued);
      }
    }
    if (r == w || !driver->ring_storage_) {
      static std::atomic<uint32_t> sdl_callback_count{0};
      silent_fills.fetch_add(1, std::memory_order_relaxed);
      g_audio_underrun_blocks.fetch_add(1, std::memory_order_relaxed);
      if (sdl_callback_count.fetch_add(1, std::memory_order_relaxed) < 10) {
        REXAPU_DEBUG("SDLCallback: no frames queued (silence)");
      }
      std::memset(data, 0, len);
      if (!driver->in_underrun_) {
        // 64-sample (~1.33 ms) fade-out prevents audible clicks on underrun entry.
        const int fade = std::min<int>(kFadeFrames, static_cast<int>(channel_samples_));
        const float inv = 1.0f / static_cast<float>(fade);
        for (int f = 0; f < fade; ++f) {
          const float gain = 1.0f - static_cast<float>(f + 1) * inv;
          for (uint8_t ch = 0; ch < out_channels; ++ch) {
            data[f * out_channels + ch] = driver->last_samples_[ch] * gain;
          }
        }
        driver->last_samples_.fill(0.0f);
        driver->in_underrun_ = true;
      }
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed while filling silence: {}", SDL_GetError());
        break;
      }
      additional_amount -= len;
    } else {
      ++filled;
      g_audio_filled_blocks.fetch_add(1, std::memory_order_relaxed);
      const float* buffer = &driver->ring_storage_[size_t(r & kRingMask) * frame_samples_];
      if (REXCVAR_GET(audio_mute)) {
        std::memset(data, 0, len);
      } else {
        switch (driver->sdl_device_channels_) {
          case 2:
            conversion::sequential_6_BE_to_interleaved_2_LE(data, buffer, channel_samples_);
            break;
          case 6:
            conversion::sequential_6_BE_to_interleaved_6_LE(data, buffer, channel_samples_);
            break;
          default:
            assert_unhandled_case(driver->sdl_device_channels_);
            break;
        }
        if (driver->in_underrun_) {
          const int fade = std::min<int>(kFadeFrames, static_cast<int>(channel_samples_));
          const float inv = 1.0f / static_cast<float>(fade);
          for (int f = 0; f < fade; ++f) {
            const float gain = static_cast<float>(f + 1) * inv;
            for (uint8_t ch = 0; ch < out_channels; ++ch) {
              data[f * out_channels + ch] *= gain;
            }
          }
          driver->in_underrun_ = false;
        }
      }
      const size_t tail_base = size_t(channel_samples_ - 1) * out_channels;
      for (uint8_t ch = 0; ch < out_channels && ch < 6; ++ch) {
        driver->last_samples_[ch] = data[tail_base + ch];
      }
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed: {}", SDL_GetError());
        driver->read_index_.store(r + 1, std::memory_order_release);
        driver->semaphore_->Release(1, nullptr);
        break;
      }
      driver->read_index_.store(r + 1, std::memory_order_release);
      auto ret = driver->semaphore_->Release(1, nullptr);
      assert_true(ret);
      additional_amount -= len;
    }
  }
  SDL_stack_free(data);
}

}  // namespace rex::audio::sdl
