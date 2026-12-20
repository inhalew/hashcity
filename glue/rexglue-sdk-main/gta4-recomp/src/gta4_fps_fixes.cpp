// 60 FPS gameplay, camera, physics, vehicle, and UI timing fixes for GTA IV.
// Ported from LibertyRecomp's FusionFix patches (Xbox 360 retail addresses)
// to ReXGlue strong symbol hooks, gated by --gta4_high_fps_fixes.

#include "gta4_init.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <mutex>

#include <rex/cvar.h>

REXCVAR_DEFINE_BOOL(
    gta4_high_fps_fixes, true, "GTA IV/Gameplay",
    "Apply high-FPS timing, physics, camera, and UI fixes so 60 FPS runs at native 30 Hz balance");

namespace gta4::fps {
namespace {

// Exact IEEE-754 constants matching retail 30 Hz reference rate.
constexpr float kOriginalFrameSeconds = 0x1.111112p-5f;      // 1.0f / 30.0f
constexpr float kPrePostMinimumTimeStep = 0x1.b4e81cp-8f;    // 1.0f / 150.0f
constexpr float kLadderHeadingAngleThreshold = 0x1.99999ap-4f;

constexpr uint32_t kGameplayTimeStepAddress = 0x82C6C2AC;          // CTimer::fTimeStep
constexpr uint32_t kTimerUnscaledElapsedAddress = 0x82C6C29C;      // CTimer unscaled elapsed
constexpr uint32_t kRawFrameCounterAddress = 0x82C6C2B8;           // CTimer raw frame counter
constexpr uint32_t kRadiansPerDegreeAddress = 0x820BEEF4;

constexpr uint32_t kMoveAchieveHeadingReturnAddress = 0x826A1B68;
constexpr uint32_t kChaseBlipRotationReturnAddress = 0x8215B73C;
constexpr uint32_t kCdSpinnerDrawStateReturnAddress = 0x82224544;
constexpr uint32_t kCdSpinnerLastFrameAddress = 0x82BD418C;

constexpr double kMillisecondsPerSecond = 0x1.f400000000000p+9;         // 1000.0
constexpr double kLogicalFramePeriodMs = 0x1.0aaaaaaaaaaabp+5;         // 1000.0 / 30.0
constexpr uint32_t kDegreesPerLogicalFrame = 21;
constexpr uint32_t kDegreesPerCircle = 360;

constexpr uint32_t kComponent65LightReturnAddress = 0x822AB200;
constexpr uint32_t kComponent66LightReturnAddress = 0x822AB21C;
constexpr uint32_t kComponent67LightReturnAddress = 0x822AB258;
constexpr uint32_t kComponent68LightReturnAddress = 0x822AB270;
constexpr uint32_t kVehicleModelIndexOffset = 0x2C;
constexpr uint32_t kBlinkPhaseMask = 0x1F;
constexpr uint32_t kComponent65Phase = 0;
constexpr uint32_t kComponent66Phase = 20;
constexpr uint32_t kComponent67Phase = 17;
constexpr uint32_t kComponent68Phase = 8;

thread_local uint32_t g_physics_update_depth = 0;

struct PhysicsUpdateScope final {
  PhysicsUpdateScope() noexcept { ++g_physics_update_depth; }
  ~PhysicsUpdateScope() { --g_physics_update_depth; }
};

class LogicalFrameCounter30Hz final {
 public:
  void Reset() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    elapsed_remainder_ms_ = 0.0;
    value_.store(0, std::memory_order_release);
  }

  void Advance(float elapsed_seconds) noexcept {
    if (!std::isfinite(elapsed_seconds) || elapsed_seconds <= 0.0f) return;
    const double clamped_s = std::min<double>(static_cast<double>(elapsed_seconds), 0.25);
    std::lock_guard<std::mutex> lock(mutex_);
    elapsed_remainder_ms_ += clamped_s * kMillisecondsPerSecond;
    while (elapsed_remainder_ms_ >= kLogicalFramePeriodMs) {
      elapsed_remainder_ms_ -= kLogicalFramePeriodMs;
      value_.fetch_add(1, std::memory_order_release);
    }
  }

  uint32_t Value() const noexcept { return value_.load(std::memory_order_acquire); }

 private:
  std::mutex mutex_;
  double elapsed_remainder_ms_ = 0.0;
  std::atomic<uint32_t> value_{0};
};

LogicalFrameCounter30Hz g_logical_frame_counter;
std::atomic<bool> g_logical_counter_ready{false};
thread_local uint32_t g_cd_spinner_last_logical_frame = 0;

inline float LoadGuestFloat(uint8_t* base, uint32_t address) noexcept {
  return std::bit_cast<float>(REX_LOAD_U32(address));
}

inline float ScalePerFrameAmount(float amount, float time_step_seconds) noexcept {
  return amount * (time_step_seconds / kOriginalFrameSeconds);
}

bool GetHelicopterBlinkPhase(uint32_t return_address, uint32_t& phase) noexcept {
  switch (return_address) {
    case kComponent65LightReturnAddress:
      phase = kComponent65Phase;
      return true;
    case kComponent66LightReturnAddress:
      phase = kComponent66Phase;
      return true;
    case kComponent67LightReturnAddress:
      phase = kComponent67Phase;
      return true;
    case kComponent68LightReturnAddress:
      phase = kComponent68Phase;
      return true;
    default:
      return false;
  }
}

void CorrectHelicopterBlinkPhase(PPCContext& ctx, uint8_t* base) noexcept {
  uint32_t target_phase = 0;
  if (!GetHelicopterBlinkPhase(static_cast<uint32_t>(ctx.lr), target_phase)) return;
  if (!g_logical_counter_ready.load(std::memory_order_acquire)) return;
  const uint32_t model_index = REX_LOAD_U16(ctx.r3.u32 + kVehicleModelIndexOffset);
  const uint32_t phase = (g_logical_frame_counter.Value() + model_index) & kBlinkPhaseMask;
  ctx.r5.u64 = (phase == target_phase) ? 1u : 0u;
}

}  // namespace
}  // namespace gta4::fps

// --- Physics PreSim / PostSim slice minimum delta (1 / 150 s floor) ---
extern "C" void sub_824797C0(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(gta4_high_fps_fixes)) {
    __imp__sub_824797C0(ctx, base);
    return;
  }
  gta4::fps::PhysicsUpdateScope scope;
  __imp__sub_824797C0(ctx, base);
}

extern "C" void sub_82476B58(PPCContext& ctx, uint8_t* base) {
  if (gta4::fps::g_physics_update_depth != 0 && REXCVAR_GET(gta4_high_fps_fixes)) {
    const float time_step = static_cast<float>(ctx.f1.f64);
    if (std::isfinite(time_step)) {
      ctx.f1.f64 = static_cast<double>(
          std::clamp(time_step, gta4::fps::kPrePostMinimumTimeStep, FLT_MAX));
    }
  }
  __imp__sub_82476B58(ctx, base);
}

extern "C" void sub_82477920(PPCContext& ctx, uint8_t* base) {
  if (gta4::fps::g_physics_update_depth != 0 && REXCVAR_GET(gta4_high_fps_fixes)) {
    const float time_step = static_cast<float>(ctx.f1.f64);
    if (std::isfinite(time_step)) {
      ctx.f1.f64 = static_cast<double>(
          std::clamp(time_step, gta4::fps::kPrePostMinimumTimeStep, FLT_MAX));
    }
  }
  __imp__sub_82477920(ctx, base);
}

// --- Ladder mount heading threshold fix ---
extern "C" void sub_823FE5F0(PPCContext& ctx, uint8_t* base) {
  if (REXCVAR_GET(gta4_high_fps_fixes) &&
      ctx.lr == gta4::fps::kMoveAchieveHeadingReturnAddress) {
    ctx.f3.f64 = static_cast<double>(gta4::fps::kLadderHeadingAngleThreshold);
  }
  __imp__sub_823FE5F0(ctx, base);
}

// --- Dynamic water force & buoyancy timestep scaling ---
extern "C" void sub_82290FA0(PPCContext& ctx, uint8_t* base) {
  if (REXCVAR_GET(gta4_high_fps_fixes)) {
    ctx.f1.f64 = static_cast<double>(gta4::fps::ScalePerFrameAmount(
        static_cast<float>(ctx.f1.f64),
        gta4::fps::LoadGuestFloat(base, gta4::fps::kGameplayTimeStepAddress)));
  }
  __imp__sub_82290FA0(ctx, base);
}

extern "C" void sub_82291048(PPCContext& ctx, uint8_t* base) {
  if (REXCVAR_GET(gta4_high_fps_fixes)) {
    ctx.f2.f64 = static_cast<double>(gta4::fps::ScalePerFrameAmount(
        static_cast<float>(ctx.f2.f64),
        gta4::fps::LoadGuestFloat(base, gta4::fps::kGameplayTimeStepAddress)));
  }
  __imp__sub_82291048(ctx, base);
}

// --- Vehicle follow-camera handbrake swing scaling ---
extern "C" void sub_825381C0(PPCContext& ctx, uint8_t* base) {
  __imp__sub_825381C0(ctx, base);
  if (REXCVAR_GET(gta4_high_fps_fixes)) {
    const float time_step =
        gta4::fps::LoadGuestFloat(base, gta4::fps::kGameplayTimeStepAddress);
    ctx.f1.f64 = static_cast<double>(
        gta4::fps::ScalePerFrameAmount(static_cast<float>(ctx.f1.f64), time_step));
  }
}

// --- 30 Hz logical frame counter for police blips, heli lights, CD spinner ---
extern "C" void sub_8227F978(PPCContext& ctx, uint8_t* base) {
  __imp__sub_8227F978(ctx, base);
  gta4::fps::g_logical_frame_counter.Reset();
  gta4::fps::g_logical_counter_ready.store(true, std::memory_order_release);
}

extern "C" void sub_8227FE40(PPCContext& ctx, uint8_t* base) {
  __imp__sub_8227FE40(ctx, base);
  const float elapsed_seconds =
      gta4::fps::LoadGuestFloat(base, gta4::fps::kTimerUnscaledElapsedAddress);
  gta4::fps::g_logical_frame_counter.Advance(elapsed_seconds);
}

extern "C" void sub_82334990(PPCContext& ctx, uint8_t* base) {
  if (REXCVAR_GET(gta4_high_fps_fixes) &&
      ctx.lr == gta4::fps::kChaseBlipRotationReturnAddress) {
    const uint32_t phase_degrees =
        (gta4::fps::g_logical_frame_counter.Value() * gta4::fps::kDegreesPerLogicalFrame) %
        gta4::fps::kDegreesPerCircle;
    const float radians_per_degree =
        gta4::fps::LoadGuestFloat(base, gta4::fps::kRadiansPerDegreeAddress);
    ctx.f1.f64 = static_cast<double>(static_cast<float>(phase_degrees) * radians_per_degree);
  }
  __imp__sub_82334990(ctx, base);
}

// --- Helicopter warning lights blink cadence ---
extern "C" void sub_822AAA30(PPCContext& ctx, uint8_t* base) {
  if (REXCVAR_GET(gta4_high_fps_fixes)) {
    gta4::fps::CorrectHelicopterBlinkPhase(ctx, base);
  }
  __imp__sub_822AAA30(ctx, base);
}

extern "C" void sub_822AAD38(PPCContext& ctx, uint8_t* base) {
  if (REXCVAR_GET(gta4_high_fps_fixes)) {
    gta4::fps::CorrectHelicopterBlinkPhase(ctx, base);
  }
  __imp__sub_822AAD38(ctx, base);
}

// --- Loading CD spinner fixed at 30 Hz cadence ---
extern "C" void sub_821F2FD8(PPCContext& ctx, uint8_t* base) {
  const uint32_t return_address = static_cast<uint32_t>(ctx.lr);
  __imp__sub_821F2FD8(ctx, base);
  if (!REXCVAR_GET(gta4_high_fps_fixes) ||
      return_address != gta4::fps::kCdSpinnerDrawStateReturnAddress) {
    return;
  }
  const uint32_t raw_frame = REX_LOAD_U32(gta4::fps::kRawFrameCounterAddress);
  const uint32_t logical_frame = gta4::fps::g_logical_frame_counter.Value();
  const bool advance = (logical_frame != gta4::fps::g_cd_spinner_last_logical_frame);
  gta4::fps::g_cd_spinner_last_logical_frame = logical_frame;
  REX_STORE_U32(gta4::fps::kCdSpinnerLastFrameAddress, advance ? (raw_frame ^ 1u) : raw_frame);
}
