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

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

#include <rex/audio/audio_driver.h>
#include <rex/thread.h>

#include <SDL3/SDL.h>

namespace rex::audio::sdl {

uint64_t GetAudioUnderrunBlockCount();
uint64_t GetAudioFilledBlockCount();
void ResetAudioBlockCounters();

class SDLAudioDriver : public AudioDriver {
 public:
  SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore);
  ~SDLAudioDriver() override;

  bool Initialize();
  void SubmitFrame(uint32_t frame_ptr) override;
  void Pause() override;
  void Resume() override;
  void Flush() override;
  void Shutdown();

 protected:
  static void SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                          int total_amount);
  void FlushQueuedFrames();

  rex::thread::Semaphore* semaphore_ = nullptr;

  SDL_AudioStream* sdl_stream_ = nullptr;
  bool sdl_initialized_ = false;
  bool silent_fallback_ = false;
  uint8_t sdl_device_channels_ = 0;

  static const uint32_t frame_frequency_ = 48000;
  static const uint32_t frame_channels_ = 6;
  static const uint32_t channel_samples_ = 256;
  static const uint32_t frame_samples_ = frame_channels_ * channel_samples_;
  static const uint32_t frame_size_ = sizeof(float) * frame_samples_;
  static const uint32_t silent_frame_duration_microseconds_ = 5333;
  static constexpr uint32_t kRingCapacity = 128;
  static constexpr uint32_t kRingMask = kRingCapacity - 1;

  std::unique_ptr<float[]> ring_storage_;
  alignas(64) std::atomic<uint32_t> write_index_{0};
  alignas(64) std::atomic<uint32_t> read_index_{0};
  std::array<float, 6> last_samples_{};
  bool in_underrun_ = false;
};

}  // namespace rex::audio::sdl
