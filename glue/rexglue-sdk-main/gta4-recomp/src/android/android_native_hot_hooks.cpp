// Native ARM64 / NEON replacements for hot guest PPC routines in GTA IV.
// All hooks preserve guest ABI registers (never clobbering r14..r31 or f14..f31)
// and fall back to the original recompiled function when disabled or outside
// contiguous 32-bit guest memory.
#include <android/log.h>
#include <arm_neon.h>
#include <sched.h>
#include <sys/auxv.h>
#include <time.h>

#ifndef HWCAP_AES
#define HWCAP_AES (1 << 3)
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>

#include "gta4_init.h"

extern std::atomic<bool> g_liberty_libmain_audio_muted;

REXCVAR_DEFINE_BOOL(
    gta4_native_hot_hooks, true, "GTA IV/Performance",
    "Use native ARM64/NEON replacements for hot guest memory, atomic, visibility, and audio routines");

REXCVAR_DEFINE_BOOL(
    gta4_arm64_constant_ftz, true, "GTA IV/Performance",
    "Keep ARM64 FPCR flush-to-zero enabled across float transitions to avoid msr fpcr stalls");

namespace {

#if defined(__aarch64__)
__attribute__((target("+crypto"), noinline))
void HwAesDecryptBlock(const uint8_t* in16, uint8_t* out16, const uint8_t* dk,
                       uint32_t rounds) noexcept {
  uint8x16_t s = vld1q_u8(in16);
  for (uint32_t r = 0; r + 1u < rounds; ++r) {
    s = vaesimcq_u8(vaesdq_u8(s, vld1q_u8(dk + r * 16u)));
  }
  s = veorq_u8(vaesdq_u8(s, vld1q_u8(dk + (rounds - 1u) * 16u)),
               vld1q_u8(dk + rounds * 16u));
  vst1q_u8(out16, s);
}

inline bool HostHasArmv8Aes() noexcept {
  static const bool supported = (getauxval(AT_HWCAP) & HWCAP_AES) != 0;
  return supported;
}
#endif

inline bool IsContiguousGuest(uint32_t address, uint32_t size) noexcept {
  const uint64_t end = uint64_t(address) + size;
  return end <= 0x100000000ull && !(address < 0xE0000000u && end > 0xE0000000u);
}

inline uint8_t LoadBE8(const uint8_t* base, uint32_t address) noexcept {
  return REX_LOAD_U8(address);
}

inline uint16_t LoadBE16(const uint8_t* base, uint32_t address) noexcept {
  uint16_t v;
  std::memcpy(&v, REX_RAW_ADDR(address), sizeof(v));
  return __builtin_bswap16(v);
}

inline int16_t LoadBES16(const uint8_t* base, uint32_t address) noexcept {
  return static_cast<int16_t>(LoadBE16(base, address));
}

inline uint32_t LoadBE32(const uint8_t* base, uint32_t address) noexcept {
  uint32_t v;
  std::memcpy(&v, REX_RAW_ADDR(address), sizeof(v));
  return __builtin_bswap32(v);
}

inline uint64_t LoadBE64(const uint8_t* base, uint32_t address) noexcept {
  uint64_t v;
  std::memcpy(&v, REX_RAW_ADDR(address), sizeof(v));
  return __builtin_bswap64(v);
}

inline float LoadBEF32(const uint8_t* base, uint32_t address) noexcept {
  uint32_t bits = LoadBE32(base, address);
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

inline double LoadBEF64(const uint8_t* base, uint32_t address) noexcept {
  uint64_t bits = LoadBE64(base, address);
  double d;
  std::memcpy(&d, &bits, sizeof(d));
  return d;
}

inline void StoreBE16(uint8_t* base, uint32_t address, uint16_t value) noexcept {
  uint16_t be = __builtin_bswap16(value);
  std::memcpy(REX_RAW_ADDR(address), &be, sizeof(be));
}

inline void StoreBE32(uint8_t* base, uint32_t address, uint32_t value) noexcept {
  uint32_t be = __builtin_bswap32(value);
  std::memcpy(REX_RAW_ADDR(address), &be, sizeof(be));
}

inline void StoreBE64(uint8_t* base, uint32_t address, uint64_t value) noexcept {
  uint64_t be = __builtin_bswap64(value);
  std::memcpy(REX_RAW_ADDR(address), &be, sizeof(be));
}

inline void StoreBEF32(uint8_t* base, uint32_t address, float value) noexcept {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  StoreBE32(base, address, bits);
}

inline float32x4_t LoadBEVecF32(const uint8_t* base, uint32_t address) noexcept {
  uint8x16_t raw = vld1q_u8(REX_RAW_ADDR(address));
  return vreinterpretq_f32_u8(vrev32q_u8(raw));
}

inline void StoreBEVecF32(uint8_t* base, uint32_t address, float32x4_t v) noexcept {
  vst1q_u8(REX_RAW_ADDR(address), vrev32q_u8(vreinterpretq_u8_f32(v)));
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. XMemCpy (sub_82A11940) & XMemCpyStreaming (sub_82A11C58)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_82A11940) {
  const uint32_t dst = ctx.r3.u32;
  const uint32_t src = ctx.r4.u32;
  const uint32_t n = ctx.r5.u32;
  if (!n) return;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(dst, n) ||
      !IsContiguousGuest(src, n)) {
    __imp__sub_82A11940(ctx, base);
    return;
  }
  std::memmove(REX_RAW_ADDR(dst), REX_RAW_ADDR(src), n);
}

REX_HOOK_RAW(sub_82A11C58) {
  const uint32_t dst = ctx.r3.u32;
  const uint32_t src = ctx.r4.u32;
  const uint32_t n = ctx.r5.u32;
  if (!n) return;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(dst, n) ||
      !IsContiguousGuest(src, n)) {
    __imp__sub_82A11C58(ctx, base);
    return;
  }
  std::memmove(REX_RAW_ADDR(dst), REX_RAW_ADDR(src), n);
}

// ---------------------------------------------------------------------------
// 2. XMemSet (sub_82A11D08)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_82A11D08) {
  const uint32_t dst = ctx.r3.u32;
  const int val = int(ctx.r4.u32 & 0xFFu);
  const uint32_t n = ctx.r5.u32;
  if (!n) return;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(dst, n)) {
    __imp__sub_82A11D08(ctx, base);
    return;
  }
  std::memset(REX_RAW_ADDR(dst), val, n);
}

// ---------------------------------------------------------------------------
// 3. Hardware Atomic Interlocked* (avoids process-wide REX_ENTER_GLOBAL_LOCK)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_8284E5C0) {
  const uint32_t addr = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || (addr & 3u) != 0 || !IsContiguousGuest(addr, 4)) {
    __imp__sub_8284E5C0(ctx, base);
    return;
  }
  auto* p = reinterpret_cast<uint32_t*>(REX_RAW_ADDR(addr));
  const uint32_t old_be = __atomic_exchange_n(p, __builtin_bswap32(ctx.r4.u32), __ATOMIC_SEQ_CST);
  ctx.r3.u64 = __builtin_bswap32(old_be);
}

REX_HOOK_RAW(sub_8284E5E0) {
  const uint32_t addr = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || (addr & 3u) != 0 || !IsContiguousGuest(addr, 4)) {
    __imp__sub_8284E5E0(ctx, base);
    return;
  }
  auto* p = reinterpret_cast<uint32_t*>(REX_RAW_ADDR(addr));
  uint32_t expected_be = __builtin_bswap32(ctx.r5.u32);
  __atomic_compare_exchange_n(p, &expected_be, __builtin_bswap32(ctx.r4.u32), false,
                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  ctx.r3.u64 = __builtin_bswap32(expected_be);
}

REX_HOOK_RAW(sub_8284E618) {
  const uint32_t addr = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || (addr & 3u) != 0 || !IsContiguousGuest(addr, 4)) {
    __imp__sub_8284E618(ctx, base);
    return;
  }
  auto* p = reinterpret_cast<uint32_t*>(REX_RAW_ADDR(addr));
  uint32_t old_be = __atomic_load_n(p, __ATOMIC_RELAXED);
  uint32_t next32;
  do {
    next32 = __builtin_bswap32(old_be) + 1u;
  } while (!__atomic_compare_exchange_n(p, &old_be, __builtin_bswap32(next32), true,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
  ctx.r3.s64 = static_cast<int32_t>(next32);
}

REX_HOOK_RAW(sub_8284E640) {
  const uint32_t addr = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || (addr & 3u) != 0 || !IsContiguousGuest(addr, 4)) {
    __imp__sub_8284E640(ctx, base);
    return;
  }
  auto* p = reinterpret_cast<uint32_t*>(REX_RAW_ADDR(addr));
  uint32_t old_be = __atomic_load_n(p, __ATOMIC_RELAXED);
  uint32_t next32;
  do {
    next32 = __builtin_bswap32(old_be) - 1u;
  } while (!__atomic_compare_exchange_n(p, &old_be, __builtin_bswap32(next32), true,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
  ctx.r3.s64 = static_cast<int32_t>(next32);
}

REX_HOOK_RAW(sub_8284E668) {
  const uint32_t addr = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || (addr & 3u) != 0 || !IsContiguousGuest(addr, 4)) {
    __imp__sub_8284E668(ctx, base);
    return;
  }
  auto* p = reinterpret_cast<uint32_t*>(REX_RAW_ADDR(addr));
  uint32_t old_be = __atomic_load_n(p, __ATOMIC_RELAXED);
  uint32_t old_host;
  uint32_t next_be;
  do {
    old_host = __builtin_bswap32(old_be);
    next_be = __builtin_bswap32(old_host + ctx.r4.u32);
  } while (!__atomic_compare_exchange_n(p, &old_be, next_be, true, __ATOMIC_SEQ_CST,
                                        __ATOMIC_RELAXED));
  ctx.r3.u64 = old_host;
}

// ---------------------------------------------------------------------------
// 4. RAGE sysSpinLock::Lock (sub_821D5F70)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_821D5F70) {
  const uint32_t addr = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || (addr & 3u) != 0 || !IsContiguousGuest(addr, 4)) {
    __imp__sub_821D5F70(ctx, base);
    return;
  }
  auto* p = reinterpret_cast<uint32_t*>(REX_RAW_ADDR(addr));
  constexpr uint32_t kLockedBE = __builtin_bswap32(1u);
  uint32_t expected = 0;
  if (__atomic_compare_exchange_n(p, &expected, kLockedBE, false, __ATOMIC_ACQUIRE,
                                  __ATOMIC_RELAXED)) [[likely]] {
    ctx.r3.u64 = 0;
    return;
  }
  uint32_t round = 0;
  for (;;) {
    while (__atomic_load_n(p, __ATOMIC_RELAXED) != 0) {
      if (round < 16) {
        for (int k = 0; k < 4; ++k) asm volatile("isb" ::: "memory");
      } else if (round < 24) {
        sched_yield();
      } else {
        const long sleep_ns = round < 40 ? 50'000 : (round < 80 ? 150'000 : 300'000);
        const timespec ts{0, sleep_ns};
        nanosleep(&ts, nullptr);
      }
      ++round;
    }
    expected = 0;
    if (__atomic_compare_exchange_n(p, &expected, kLockedBE, false, __ATOMIC_ACQUIRE,
                                    __ATOMIC_RELAXED)) {
      ctx.r3.u64 = 0;
      return;
    }
  }
}

// ---------------------------------------------------------------------------
// 5. Sphere-vs-occluder visibility test (sub_822A22C0)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_822A22C0) {
  if (!REXCVAR_GET(gta4_native_hot_hooks)) {
    __imp__sub_822A22C0(ctx, base);
    return;
  }
  const uint32_t table_ptr = ctx.r3.u32;
  const uint32_t bucket = ctx.r4.u32;
  const uint32_t center_ptr = ctx.r5.u32 & ~0xFu;
  const float neg_radius = 0.0f - float(ctx.f1.f64);
  if (!IsContiguousGuest(table_ptr, 4) || !IsContiguousGuest(center_ptr, 16)) {
    __imp__sub_822A22C0(ctx, base);
    return;
  }
  const uint32_t table_base = LoadBE32(base, table_ptr);
  const uint32_t bucket_addr = table_base + bucket * 21888u;
  if (!IsContiguousGuest(bucket_addr, 16388u)) {
    __imp__sub_822A22C0(ctx, base);
    return;
  }
  const int32_t vol_count = int32_t(LoadBE32(base, bucket_addr + 16384u));
  if (vol_count <= 0) {
    ctx.r3.u64 = 0;
    return;
  }
  if (!IsContiguousGuest(bucket_addr, uint32_t(vol_count) * 256u)) {
    __imp__sub_822A22C0(ctx, base);
    return;
  }
  const float32x4_t center = LoadBEVecF32(base, center_ptr);
  const float px = vgetq_lane_f32(center, 0);
  const float py = vgetq_lane_f32(center, 1);
  const float pz = vgetq_lane_f32(center, 2);

  for (int32_t i = 0; i < vol_count; ++i) {
    const uint32_t vol = bucket_addr + uint32_t(i) * 256u;
    if (LoadBE32(base, vol + 224u) != 0) continue;
    const int32_t plane_count = int32_t(LoadBE32(base, vol + 236u));
    if (plane_count < 0 || uint32_t(plane_count) > 14u) {
      __imp__sub_822A22C0(ctx, base);
      return;
    }
    bool outside = false;
    for (int32_t k = 0; k < plane_count; ++k) {
      const float32x4_t pl = LoadBEVecF32(base, (vol + uint32_t(k) * 16u) & ~0xFu);
      const float dot =
          (vgetq_lane_f32(pl, 0) * px + vgetq_lane_f32(pl, 1) * py) + vgetq_lane_f32(pl, 2) * pz;
      if ((dot - vgetq_lane_f32(pl, 3)) > neg_radius) {
        outside = true;
        break;
      }
    }
    if (!outside) {
      ctx.r3.u64 = 1;
      return;
    }
  }
  ctx.r3.u64 = 0;
}

// ---------------------------------------------------------------------------
// 6. AABB-vs-occluder visibility test (sub_822A0CC0)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_822A0CC0) {
  if (!REXCVAR_GET(gta4_native_hot_hooks)) {
    __imp__sub_822A0CC0(ctx, base);
    return;
  }
  const uint32_t table_ptr = ctx.r3.u32;
  const uint32_t bucket = ctx.r5.u32;
  const uint32_t min_ptr = ctx.r6.u32;
  const uint32_t max_ptr = ctx.r7.u32;
  const uint32_t mtx_ptr = ctx.r8.u32;
  if (!IsContiguousGuest(table_ptr, 4)) {
    __imp__sub_822A0CC0(ctx, base);
    return;
  }
  const uint32_t table_base = LoadBE32(base, table_ptr);
  const uint32_t bucket_addr = table_base + bucket * 21888u;
  if (!IsContiguousGuest(bucket_addr, 16388u)) {
    __imp__sub_822A0CC0(ctx, base);
    return;
  }
  const int32_t vol_count = int32_t(LoadBE32(base, bucket_addr + 16384u));
  if (vol_count <= 0) {
    ctx.r3.u64 = 0;
    return;
  }
  if (!IsContiguousGuest(min_ptr, 12) || !IsContiguousGuest(max_ptr, 12) ||
      (mtx_ptr && !IsContiguousGuest(mtx_ptr & ~0xFu, 64)) ||
      !IsContiguousGuest(bucket_addr, uint32_t(vol_count) * 256u)) {
    __imp__sub_822A0CC0(ctx, base);
    return;
  }

  const float minx = LoadBEF32(base, min_ptr + 0u);
  const float miny = LoadBEF32(base, min_ptr + 4u);
  const float minz = LoadBEF32(base, min_ptr + 8u);
  const float maxx = LoadBEF32(base, max_ptr + 0u);
  const float maxy = LoadBEF32(base, max_ptr + 4u);
  const float maxz = LoadBEF32(base, max_ptr + 8u);

  const float y4[4] = {miny, miny, maxy, maxy};
  const float z4[4] = {minz, maxz, minz, maxz};
  float32x4_t cx0 = vdupq_n_f32(minx);
  float32x4_t cy0 = vld1q_f32(y4);
  float32x4_t cz0 = vld1q_f32(z4);
  float32x4_t cx1 = vdupq_n_f32(maxx);
  float32x4_t cy1 = cy0;
  float32x4_t cz1 = cz0;

  if (mtx_ptr != 0) {
    const uint32_t m = mtx_ptr & ~0xFu;
    const float32x4_t r0 = LoadBEVecF32(base, m + 0u);
    const float32x4_t r1 = LoadBEVecF32(base, m + 16u);
    const float32x4_t r2 = LoadBEVecF32(base, m + 32u);
    const float32x4_t r3 = LoadBEVecF32(base, m + 48u);

    const auto xform = [&](float32x4_t x, float32x4_t y, float32x4_t z,
                           float32x4_t& ox, float32x4_t& oy, float32x4_t& oz) {
      ox = vaddq_f32(vaddq_f32(vmulq_n_f32(x, vgetq_lane_f32(r0, 0)),
                               vmulq_n_f32(y, vgetq_lane_f32(r1, 0))),
                     vaddq_f32(vmulq_n_f32(z, vgetq_lane_f32(r2, 0)),
                               vdupq_n_f32(vgetq_lane_f32(r3, 0))));
      oy = vaddq_f32(vaddq_f32(vmulq_n_f32(x, vgetq_lane_f32(r0, 1)),
                               vmulq_n_f32(y, vgetq_lane_f32(r1, 1))),
                     vaddq_f32(vmulq_n_f32(z, vgetq_lane_f32(r2, 1)),
                               vdupq_n_f32(vgetq_lane_f32(r3, 1))));
      oz = vaddq_f32(vaddq_f32(vmulq_n_f32(x, vgetq_lane_f32(r0, 2)),
                               vmulq_n_f32(y, vgetq_lane_f32(r1, 2))),
                     vaddq_f32(vmulq_n_f32(z, vgetq_lane_f32(r2, 2)),
                               vdupq_n_f32(vgetq_lane_f32(r3, 2))));
    };
    float32x4_t nx0, ny0, nz0, nx1, ny1, nz1;
    xform(cx0, cy0, cz0, nx0, ny0, nz0);
    xform(cx1, cy1, cz1, nx1, ny1, nz1);
    cx0 = nx0; cy0 = ny0; cz0 = nz0;
    cx1 = nx1; cy1 = ny1; cz1 = nz1;
  }

  for (int32_t i = 0; i < vol_count; ++i) {
    const uint32_t vol = bucket_addr + uint32_t(i) * 256u;
    if (LoadBE32(base, vol + 224u) != 0) continue;
    const int32_t plane_count = int32_t(LoadBE32(base, vol + 236u));
    if (plane_count < 0 || uint32_t(plane_count) > 14u) {
      __imp__sub_822A0CC0(ctx, base);
      return;
    }
    int32_t k = 0;
    for (; k < plane_count; ++k) {
      const float32x4_t pl = LoadBEVecF32(base, (vol + uint32_t(k) * 16u) & ~0xFu);
      const float32x4_t d0 = vaddq_f32(
          vaddq_f32(vmulq_n_f32(cx0, vgetq_lane_f32(pl, 0)),
                    vmulq_n_f32(cy0, vgetq_lane_f32(pl, 1))),
          vmulq_n_f32(cz0, vgetq_lane_f32(pl, 2)));
      const float32x4_t d1 = vaddq_f32(
          vaddq_f32(vmulq_n_f32(cx1, vgetq_lane_f32(pl, 0)),
                    vmulq_n_f32(cy1, vgetq_lane_f32(pl, 1))),
          vmulq_n_f32(cz1, vgetq_lane_f32(pl, 2)));
      const float32x4_t pw = vdupq_n_f32(vgetq_lane_f32(pl, 3));
      const uint32x4_t all_gt = vandq_u32(vcgtq_f32(d0, pw), vcgtq_f32(d1, pw));
      if (vminvq_u32(all_gt) != 0u) break;
    }
    if (k == plane_count) {
      ctx.r3.u64 = 1;
      return;
    }
  }
  ctx.r3.u64 = 0;
}

// ---------------------------------------------------------------------------
// 7. RAGE 16-bit PCM Resampler + Gain Ramp (sub_821B0310)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_821B0310) {
  if (!REXCVAR_GET(gta4_native_hot_hooks)) {
    __imp__sub_821B0310(ctx, base);
    return;
  }
  uint32_t src_ptr = ctx.r3.u32;
  uint32_t dst_ptr = ctx.r5.u32;
  const int32_t sample_count = ctx.r6.s32;
  const uint32_t state_ptr = ctx.r7.u32;

  if (sample_count <= 0 || (dst_ptr & 15u) != 0 || !IsContiguousGuest(state_ptr, 64u)) {
    __imp__sub_821B0310(ctx, base);
    return;
  }
  const uint8_t ch_stride = LoadBE8(base, state_ptr + 13u);
  if (ch_stride == 0) {
    __imp__sub_821B0310(ctx, base);
    return;
  }

  constexpr uint32_t kBaseB = static_cast<uint32_t>(-2113142784);  // 0x820C0000u
  constexpr uint32_t kBaseA = static_cast<uint32_t>(-2113208320);  // 0x820B0000u
  const double scale_2p32 = LoadBEF64(base, kBaseB - 4600u);
  const double inv_2p32 = LoadBEF64(base, kBaseB - 4608u);
  const float step_8f = LoadBEF32(base, kBaseA + 31404u);

  const float cur_gain = LoadBEF32(base, state_ptr + 36u);
  const float target_gain = LoadBEF32(base, state_ptr + 40u);
  const float pitch = LoadBEF32(base, state_ptr + 44u);
  const float phase_f = LoadBEF32(base, state_ptr + 48u);

  const double step_d = double(pitch) * scale_2p32;
  const double phase_d = double(phase_f) * scale_2p32;
  if (std::isnan(step_d) || std::isnan(phase_d) || step_d < 0.0 || phase_d < 0.0 ||
      step_d > double(std::numeric_limits<int64_t>::max()) ||
      phase_d > double(std::numeric_limits<int64_t>::max())) {
    __imp__sub_821B0310(ctx, base);
    return;
  }

  uint64_t step64 = uint64_t(int64_t(step_d));
  uint64_t phase64 = uint64_t(int64_t(phase_d));
  const uint32_t out_blocks = uint32_t((sample_count + 7) / 8);
  const uint64_t max_pos = phase64 + uint64_t(out_blocks) * 8ull * step64;
  const uint64_t max_src_bytes = ((max_pos >> 32) + 2ull) * 2ull;
  if (max_src_bytes > 0x10000000ull ||
      !IsContiguousGuest(src_ptr, uint32_t(max_src_bytes)) ||
      !IsContiguousGuest(dst_ptr, out_blocks * 32u)) {
    __imp__sub_821B0310(ctx, base);
    return;
  }

  if (g_liberty_libmain_audio_muted.load(std::memory_order_relaxed)) {
    StoreBEF32(base, state_ptr + 36u, target_gain);
    const uint64_t total_p = phase64 + uint64_t(out_blocks) * 8ull * step64;
    src_ptr += uint32_t(total_p >> 32) << 1;
    phase64 = total_p & 0xFFFFFFFFull;
    std::memset(REX_RAW_ADDR(dst_ptr), 0, out_blocks * 32u);
    dst_ptr += out_blocks * 32u;
    const uint32_t stride_bytes = uint32_t(ch_stride) << 1;
    const uint32_t src_frames = (src_ptr - LoadBE32(base, state_ptr + 0u)) / stride_bytes;
    const uint32_t max_src = LoadBE32(base, state_ptr + 4u);
    StoreBE32(base, state_ptr + 8u, src_frames < max_src ? src_frames : max_src);
    const uint32_t dst_samples = (dst_ptr - LoadBE32(base, state_ptr + 20u)) >> 2;
    const uint32_t max_dst = LoadBE32(base, state_ptr + 24u);
    StoreBE32(base, state_ptr + 28u, dst_samples < max_dst ? dst_samples : max_dst);
    StoreBEF32(base, state_ptr + 48u, float(double(phase64) * inv_2p32));
    return;
  }

  // Note: in gta4_recomp.4.cpp, ramp0 (kBaseB-5056) pairs with out+16 (gain1)
  // and ramp1 (kBaseB-4944) pairs with out+0 (gain0).
  const float32x4_t ramp0 = LoadBEVecF32(base, (kBaseB - 4944u) & ~0xFu);
  const float32x4_t ramp1 = LoadBEVecF32(base, (kBaseB - 5056u) & ~0xFu);

  StoreBEF32(base, state_ptr + 36u, target_gain);
  const float dg =
      float(double(float(double(target_gain) - double(cur_gain))) / double(float(double(sample_count))));
  float32x4_t gain0 = vfmaq_n_f32(vdupq_n_f32(cur_gain), ramp0, dg);
  float32x4_t gain1 = vfmaq_n_f32(vdupq_n_f32(cur_gain), ramp1, dg);
  const float32x4_t gain_step = vdupq_n_f32(float(double(dg) * double(step_8f)));

  const float32x4_t kInv32768 = vdupq_n_f32(1.0f / 32768.0f);
  const float32x4_t kInv2p31 = vdupq_n_f32(1.0f / 2147483648.0f);

  for (uint32_t blk = 0; blk < out_blocks; ++blk) {
    int32_t s0[8];
    int32_t s1[8];
    uint32_t fr[8];
    uint64_t p = phase64;
    for (int k = 0; k < 8; ++k) {
      const uint32_t off = uint32_t(p >> 32) << 1;
      const uint8_t* sp = REX_RAW_ADDR(src_ptr + off);
      uint16_t w0, w1;
      std::memcpy(&w0, sp, sizeof(w0));
      std::memcpy(&w1, sp + 2, sizeof(w1));
      s0[k] = int16_t(__builtin_bswap16(w0));
      s1[k] = int16_t(__builtin_bswap16(w1));
      fr[k] = uint32_t(p) >> 1;
      p += step64;
    }
    src_ptr += uint32_t(p >> 32) << 1;
    phase64 = p & 0xFFFFFFFFull;

    const float32x4_t f0_lo = vmulq_f32(vcvtq_f32_s32(vld1q_s32(s0)), kInv32768);
    const float32x4_t f1_lo = vmulq_f32(vcvtq_f32_s32(vld1q_s32(s1)), kInv32768);
    const float32x4_t t_lo = vmulq_f32(vcvtq_f32_u32(vld1q_u32(fr)), kInv2p31);
    const float32x4_t out_lo =
        vfmaq_f32(vmulq_f32(f0_lo, gain0), vsubq_f32(f1_lo, f0_lo), vmulq_f32(t_lo, gain0));
    vst1q_u8(REX_RAW_ADDR(dst_ptr), vrev32q_u8(vreinterpretq_u8_f32(out_lo)));

    const float32x4_t f0_hi = vmulq_f32(vcvtq_f32_s32(vld1q_s32(s0 + 4)), kInv32768);
    const float32x4_t f1_hi = vmulq_f32(vcvtq_f32_s32(vld1q_s32(s1 + 4)), kInv32768);
    const float32x4_t t_hi = vmulq_f32(vcvtq_f32_u32(vld1q_u32(fr + 4)), kInv2p31);
    const float32x4_t out_hi =
        vfmaq_f32(vmulq_f32(f0_hi, gain1), vsubq_f32(f1_hi, f0_hi), vmulq_f32(t_hi, gain1));
    vst1q_u8(REX_RAW_ADDR(dst_ptr + 16u), vrev32q_u8(vreinterpretq_u8_f32(out_hi)));

    dst_ptr += 32u;
    gain0 = vaddq_f32(gain0, gain_step);
    gain1 = vaddq_f32(gain1, gain_step);
  }

  const uint32_t stride_bytes = uint32_t(ch_stride) << 1;
  const uint32_t src_frames = (src_ptr - LoadBE32(base, state_ptr + 0u)) / stride_bytes;
  const uint32_t max_src = LoadBE32(base, state_ptr + 4u);
  StoreBE32(base, state_ptr + 8u, src_frames < max_src ? src_frames : max_src);

  const uint32_t dst_samples = (dst_ptr - LoadBE32(base, state_ptr + 20u)) >> 2;
  const uint32_t max_dst = LoadBE32(base, state_ptr + 24u);
  StoreBE32(base, state_ptr + 28u, dst_samples < max_dst ? dst_samples : max_dst);

  StoreBEF32(base, state_ptr + 48u, float(double(phase64) * inv_2p32));
}

// ---------------------------------------------------------------------------
// 8. RAGE fwPool Linear Lookup by Entity Ptr (sub_82146690 + 8 sibling pools)
// ---------------------------------------------------------------------------
namespace {

template <uint32_t kPoolPtrAddr, auto FallbackFn>
inline void FastFwPoolLookup(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(kPoolPtrAddr, 4u)) {
    FallbackFn(ctx, base);
    return;
  }
  const uint32_t pool = LoadBE32(base, kPoolPtrAddr);
  if (!IsContiguousGuest(pool, 16u)) {
    FallbackFn(ctx, base);
    return;
  }
  const int32_t count = int32_t(LoadBE32(base, pool + 8u));
  if (count <= 0) {
    ctx.r3.s64 = -1;
    return;
  }
  const uint32_t elems_ptr = LoadBE32(base, pool + 0u);
  const uint32_t flags_ptr = LoadBE32(base, pool + 4u);
  const uint32_t stride = LoadBE32(base, pool + 12u);
  const uint64_t elem_span = uint64_t(uint32_t(count)) * uint64_t(stride);
  if (!IsContiguousGuest(flags_ptr, uint32_t(count)) || elem_span > 0x20000000ull ||
      !IsContiguousGuest(elems_ptr, uint32_t(elem_span) + 12u)) {
    FallbackFn(ctx, base);
    return;
  }

  const uint32_t target = ctx.r3.u32;
  const uint8_t* flags = REX_RAW_ADDR(flags_ptr);
  const uint8_t* elems_base = REX_RAW_ADDR(elems_ptr);
  int32_t i = 0;

  for (; i + 16 <= count; i += 16) {
    // Occupied slots have bit 7 == 0, which corresponds to int8_t >= 0.
    const int8x16_t v = vld1q_s8(reinterpret_cast<const int8_t*>(flags + i));
    const uint8x16_t occ = vcgeq_s8(v, vdupq_n_s8(0));
    if (vmaxvq_u8(occ) == 0u) continue;
    for (int32_t k = 0; k < 16; ++k) {
      if ((flags[i + k] & 0x80u) != 0u) continue;
      const uint32_t idx = uint32_t(i + k);
      const uint32_t guest_elem = elems_ptr + idx * stride;
      if (guest_elem == 0u) continue;
      uint32_t be_val;
      std::memcpy(&be_val, elems_base + uint64_t(idx) * stride + 8u, sizeof(be_val));
      if (__builtin_bswap32(be_val) == target) {
        ctx.r3.u64 = idx;
        return;
      }
    }
  }
  for (; i < count; ++i) {
    if ((flags[i] & 0x80u) != 0u) continue;
    const uint32_t idx = uint32_t(i);
    const uint32_t guest_elem = elems_ptr + idx * stride;
    if (guest_elem == 0u) continue;
    uint32_t be_val;
    std::memcpy(&be_val, elems_base + uint64_t(idx) * stride + 8u, sizeof(be_val));
    if (__builtin_bswap32(be_val) == target) {
      ctx.r3.u64 = idx;
      return;
    }
  }
  ctx.r3.s64 = -1;
}

}  // namespace

REX_HOOK_RAW(sub_82146690) { FastFwPoolLookup<0x82C6C3D8u, __imp__sub_82146690>(ctx, base); }
REX_HOOK_RAW(sub_82266198) { FastFwPoolLookup<0x82C57DC0u, __imp__sub_82266198>(ctx, base); }
REX_HOOK_RAW(sub_821E0900) { FastFwPoolLookup<0x82B95ED0u, __imp__sub_821E0900>(ctx, base); }
REX_HOOK_RAW(sub_82200F98) { FastFwPoolLookup<0x83081020u, __imp__sub_82200F98>(ctx, base); }
REX_HOOK_RAW(sub_825FC348) { FastFwPoolLookup<0x830960C0u, __imp__sub_825FC348>(ctx, base); }
REX_HOOK_RAW(sub_825146A0) { FastFwPoolLookup<0x83032768u, __imp__sub_825146A0>(ctx, base); }
REX_HOOK_RAW(sub_82288C58) { FastFwPoolLookup<0x82C6C3F4u, __imp__sub_82288C58>(ctx, base); }
REX_HOOK_RAW(sub_821E6580) { FastFwPoolLookup<0x82B97814u, __imp__sub_821E6580>(ctx, base); }
REX_HOOK_RAW(sub_8235FA58) { FastFwPoolLookup<0x83030470u, __imp__sub_8235FA58>(ctx, base); }

// ---------------------------------------------------------------------------
// 9. Signed Big-Endian int32 Comparator (sub_821C6C60)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_821C6C60) {
  const uint32_t a_ptr = ctx.r3.u32;
  const uint32_t b_ptr = ctx.r4.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(a_ptr, 4u) ||
      !IsContiguousGuest(b_ptr, 4u)) {
    __imp__sub_821C6C60(ctx, base);
    return;
  }
  const int32_t a = int32_t(LoadBE32(base, a_ptr));
  const int32_t b = int32_t(LoadBE32(base, b_ptr));
  ctx.r3.s64 = (a < b) ? -1ll : ((a > b) ? 1ll : 0ll);
}

// ---------------------------------------------------------------------------
// 10. Xbox 360 CRT qsort (sub_82A01A20)
// ---------------------------------------------------------------------------
namespace {

inline void SwapGuestElements(uint8_t* raw, uint32_t i, uint32_t j, uint32_t width,
                              uint8_t* scratch) noexcept {
  if (i == j) return;
  uint8_t* a = raw + uint64_t(i) * width;
  uint8_t* b = raw + uint64_t(j) * width;
  if (width == 4u) {
    uint32_t va, vb;
    std::memcpy(&va, a, 4);
    std::memcpy(&vb, b, 4);
    std::memcpy(a, &vb, 4);
    std::memcpy(b, &va, 4);
    return;
  }
  std::memcpy(scratch, a, width);
  std::memcpy(a, b, width);
  std::memcpy(b, scratch, width);
}

template <typename Less>
void InsertionSortRange(uint8_t* raw, uint32_t lo, uint32_t hi, uint32_t width, uint8_t* scratch,
                        Less&& less) {
  for (uint32_t i = lo + 1u; i <= hi; ++i) {
    for (uint32_t j = i; j > lo && less(j, j - 1u); --j) {
      SwapGuestElements(raw, j, j - 1u, width, scratch);
    }
  }
}

template <typename Less>
void SiftDownRange(uint8_t* raw, uint32_t base_idx, uint32_t root, uint32_t n, uint32_t width,
                   uint8_t* scratch, Less&& less) {
  for (;;) {
    uint32_t child = root * 2u + 1u;
    if (child >= n) break;
    if (child + 1u < n && less(base_idx + child, base_idx + child + 1u)) {
      ++child;
    }
    if (!less(base_idx + root, base_idx + child)) break;
    SwapGuestElements(raw, base_idx + root, base_idx + child, width, scratch);
    root = child;
  }
}

template <typename Less>
void HeapsortRange(uint8_t* raw, uint32_t lo, uint32_t hi, uint32_t width, uint8_t* scratch,
                   Less&& less) {
  const uint32_t n = hi - lo + 1u;
  for (uint32_t i = n / 2u; i > 0u; --i) {
    SiftDownRange(raw, lo, i - 1u, n, width, scratch, less);
  }
  for (uint32_t end = n; end > 1u; --end) {
    SwapGuestElements(raw, lo, lo + end - 1u, width, scratch);
    SiftDownRange(raw, lo, 0u, end - 1u, width, scratch, less);
  }
}

template <typename Less>
void IntroSortRange(uint8_t* raw, uint32_t lo, uint32_t hi, uint32_t width, int depth_limit,
                    uint8_t* scratch, Less&& less) {
  while (hi > lo) {
    const uint32_t count = hi - lo + 1u;
    if (count <= 16u) {
      InsertionSortRange(raw, lo, hi, width, scratch, less);
      return;
    }
    if (depth_limit <= 0) {
      HeapsortRange(raw, lo, hi, width, scratch, less);
      return;
    }
    --depth_limit;

    // Median-of-3 pivot placed at `hi` so pivot always stays at a valid guest address.
    const uint32_t mid = lo + (count >> 1);
    if (less(mid, lo)) SwapGuestElements(raw, lo, mid, width, scratch);
    if (less(hi, lo)) SwapGuestElements(raw, lo, hi, width, scratch);
    if (less(hi, mid)) SwapGuestElements(raw, mid, hi, width, scratch);
    SwapGuestElements(raw, mid, hi, width, scratch);

    // Strictly-bounded partition around pivot at `hi`.
    uint32_t left = lo;
    uint32_t right = hi - 1u;
    for (;;) {
      while (left <= right && less(left, hi)) ++left;
      while (right > left && less(hi, right)) --right;
      if (left >= right) break;
      SwapGuestElements(raw, left, right, width, scratch);
      ++left;
      --right;
    }
    SwapGuestElements(raw, left, hi, width, scratch);
    const uint32_t p = left;

    const uint32_t left_count = (p > lo) ? (p - lo) : 0u;
    const uint32_t right_count = (hi > p) ? (hi - p) : 0u;
    if (left_count < right_count) {
      if (p > lo + 1u) IntroSortRange(raw, lo, p - 1u, width, depth_limit, scratch, less);
      lo = p + 1u;
    } else {
      if (p + 1u < hi) IntroSortRange(raw, p + 1u, hi, width, depth_limit, scratch, less);
      if (p == 0u) return;
      hi = p - 1u;
    }
  }
}

}  // namespace

REX_HOOK_RAW(sub_82A01A20) {
  const uint32_t arr = ctx.r3.u32;
  const uint32_t num = ctx.r4.u32;
  const uint32_t width = ctx.r5.u32;
  const uint32_t cmp_fn = ctx.r6.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || arr == 0u || width == 0u || cmp_fn == 0u ||
      width > 256u) {
    __imp__sub_82A01A20(ctx, base);
    return;
  }
  if (num < 2u) return;

  const uint64_t total_bytes = uint64_t(num) * uint64_t(width);
  if (total_bytes > 0x10000000ull || !IsContiguousGuest(arr, uint32_t(total_bytes))) {
    __imp__sub_82A01A20(ctx, base);
    return;
  }

  uint8_t* raw = REX_RAW_ADDR(arr);

  // Fast-path: signed big-endian int32 comparator (sub_821C6C60) with zero PPC indirect calls.
  if (cmp_fn == 0x821C6C60u && width >= 4u) {
    if (width == 4u) {
      struct BE32Elem {
        uint8_t b[4];
      };
      auto* elems = reinterpret_cast<BE32Elem*>(raw);
      std::sort(elems, elems + num, [](const BE32Elem& a, const BE32Elem& b) noexcept {
        uint32_t va, vb;
        std::memcpy(&va, a.b, 4);
        std::memcpy(&vb, b.b, 4);
        return int32_t(__builtin_bswap32(va)) < int32_t(__builtin_bswap32(vb));
      });
      return;
    }
    uint8_t scratch[256];
    const int depth = 2 * int(std::bit_width(num));
    IntroSortRange(raw, 0u, num - 1u, width, depth, scratch,
                   [raw, width](uint32_t ia, uint32_t ib) noexcept -> bool {
                     uint32_t va, vb;
                     std::memcpy(&va, raw + uint64_t(ia) * width, 4);
                     std::memcpy(&vb, raw + uint64_t(ib) * width, 4);
                     return int32_t(__builtin_bswap32(va)) < int32_t(__builtin_bswap32(vb));
                   });
    return;
  }

  PPCFunc* cmp = nullptr;
  if (uint32_t(cmp_fn - REX_CODE_BASE) < REX_CODE_SIZE + REX_THUNK_RESERVE_SIZE) [[likely]] {
    cmp = REX_LOOKUP_FUNC(base, cmp_fn);
  }
  if (!cmp) {
    cmp = rex::runtime::ResolveIndirectFunction(cmp_fn);
  }
  if (!cmp) {
    __imp__sub_82A01A20(ctx, base);
    return;
  }

  const uint64_t saved_lr = ctx.lr;
  uint8_t scratch[256];
  const int depth = 2 * int(std::bit_width(num));
  IntroSortRange(raw, 0u, num - 1u, width, depth, scratch,
                 [&ctx, base, arr, width, cmp](uint32_t ia, uint32_t ib) -> bool {
                   ctx.r3.u64 = arr + ia * width;
                   ctx.r4.u64 = arr + ib * width;
                   cmp(ctx, base);
                   return ctx.r3.s32 < 0;
                 });
  ctx.lr = saved_lr;
}

// ---------------------------------------------------------------------------
// 11. Spatial Grid Bucket Sort & Indexer (sub_82556BA8) — O(N^2 + 14400*N) -> O(N log N + 14400)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_82556BA8) {
  constexpr uint32_t kListAddr = 0x82AA30B0u;
  constexpr uint32_t kGridBase = 0x82C11D00u;
  constexpr uint32_t kGridCells = 14400u;
  constexpr uint32_t kDoneFlagAddr = 0x8308F868u;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(kListAddr, 12u) ||
      !IsContiguousGuest(kGridBase, kGridCells * 12u) || !IsContiguousGuest(kDoneFlagAddr, 1u)) {
    __imp__sub_82556BA8(ctx, base);
    return;
  }
  const int32_t count = int32_t(LoadBE32(base, kListAddr + 4u));
  const uint32_t ptrs_addr = LoadBE32(base, kListAddr + 8u);
  if (count > 65535 || (count > 0 && !IsContiguousGuest(ptrs_addr, uint32_t(count) * 4u))) {
    __imp__sub_82556BA8(ctx, base);
    return;
  }

  static std::atomic<bool> s_logged{false};
  if (!s_logged.exchange(true, std::memory_order_relaxed)) {
    __android_log_print(ANDROID_LOG_INFO, "HashCity",
                        "hot-hook: sub_82556BA8 native grid sort active (count=%d)", count);
  }

  uint8_t* grid_raw = REX_RAW_ADDR(kGridBase);
  if (count <= 0) {
    constexpr uint32_t kEmptyRange = 0xFFFFFFFFu;
    for (uint32_t cell = 0; cell < kGridCells; ++cell) {
      std::memcpy(grid_raw + uint64_t(cell) * 12u + 8u, &kEmptyRange, sizeof(kEmptyRange));
    }
    REX_STORE_U8(kDoneFlagAddr, 1u);
    return;
  }

  struct GridItem {
    int32_t key;
    uint32_t ptr_be;
  };
  thread_local std::vector<GridItem> items;
  items.resize(size_t(count));

  const float f27 = LoadBEF32(base, 0x82000000u + 3400u);
  const float f28 = LoadBEF32(base, 0x820C0000u - 4620u);
  const float f29 = LoadBEF32(base, 0x820C0000u - 4616u);
  const float f30 = LoadBEF32(base, 0x82070000u + 15620u);
  const float f31 = LoadBEF32(base, 0x820C0000u - 4220u);
  const double d27 = double(f27);
  const double d28 = double(f28);
  const double d29 = double(f29);
  const double d30 = double(f30);
  const double d31 = double(f31);

  const auto ppc_grid_coord = [d27, d28, d29, d30, d31](float v) noexcept -> int32_t {
    const double x = double(float(std::fma(double(v), d31, d30)));
    const double m = (x >= 0.0) ? d29 : d28;
    const double t = double(float(x - m));
    const double r = double(float(t + m));
    const double diff = double(float(x - r));
    const double rm1 = double(float(r - d27));
    const double res = (diff >= 0.0) ? r : rm1;
    if (std::isnan(res) || res < double(INT32_MIN)) return INT32_MIN;
    if (res > double(INT32_MAX)) return INT32_MAX;
    return static_cast<int32_t>(res);
  };

  uint8_t* ptrs_raw = REX_RAW_ADDR(ptrs_addr);
  for (int32_t i = 0; i < count; ++i) {
    uint32_t ptr_be = 0;
    std::memcpy(&ptr_be, ptrs_raw + uint64_t(i) * 4u, sizeof(ptr_be));
    const uint32_t elem = __builtin_bswap32(ptr_be);
    if (!IsContiguousGuest(elem, 12u)) {
      __imp__sub_82556BA8(ctx, base);
      return;
    }
    const float val_z = LoadBEF32(base, elem + 8u);
    const float val_x = LoadBEF32(base, elem + 4u);
    const int32_t key =
        int32_t(uint32_t(ppc_grid_coord(val_z)) * 120u + uint32_t(ppc_grid_coord(val_x)));
    items[size_t(i)] = {key, ptr_be};
  }

  std::sort(items.begin(), items.end(),
            [](const GridItem& a, const GridItem& b) noexcept { return a.key < b.key; });

  for (int32_t i = 0; i < count; ++i) {
    std::memcpy(ptrs_raw + uint64_t(i) * 4u, &items[size_t(i)].ptr_be, sizeof(uint32_t));
  }

  constexpr uint32_t kEmptyRange = 0xFFFFFFFFu;
  for (uint32_t cell = 0; cell < kGridCells; ++cell) {
    std::memcpy(grid_raw + uint64_t(cell) * 12u + 8u, &kEmptyRange, sizeof(kEmptyRange));
  }

  for (int32_t i = 0; i < count;) {
    const int32_t key = items[size_t(i)].key;
    const int32_t run_start = i;
    do {
      ++i;
    } while (i < count && items[size_t(i)].key == key);
    if (uint32_t(key) < kGridCells) {
      const uint16_t s_be = __builtin_bswap16(uint16_t(run_start));
      const uint16_t e_be = __builtin_bswap16(uint16_t(i - 1));
      uint8_t* entry = grid_raw + uint64_t(uint32_t(key)) * 12u;
      std::memcpy(entry + 8u, &s_be, sizeof(s_be));
      std::memcpy(entry + 10u, &e_be, sizeof(e_be));
    }
  }
  REX_STORE_U8(kDoneFlagAddr, 1u);
}

// ---------------------------------------------------------------------------
// 12. 16-bit Bounded strlen (sub_82221768)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_82221768) {
  const uint32_t addr = ctx.r3.u32;
  if (addr == 0u) return;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(addr, 1u)) {
    __imp__sub_82221768(ctx, base);
    return;
  }
  const uint64_t limit =
      (addr < 0xE0000000u) ? (0xE0000000ull - addr) : (0x100000000ull - addr);
  const size_t scan_max = static_cast<size_t>(std::min<uint64_t>(limit, 65536ull));
  const uint8_t* start = REX_RAW_ADDR(addr);
  const void* nul = std::memchr(start, 0, scan_max);
  if (nul != nullptr) {
    ctx.r3.u64 = static_cast<uint64_t>(static_cast<const uint8_t*>(nul) - start) & 0xFFFFu;
    return;
  }
  __imp__sub_82221768(ctx, base);
}

// ---------------------------------------------------------------------------
// 13. Hardware ARMv8 Crypto AES-128 Decrypt (sub_8286AF60, runtime HWCAP_AES)
// ---------------------------------------------------------------------------
#if defined(__aarch64__)
REX_HOOK_RAW(sub_8286AF60) {
  const uint32_t in_addr = ctx.r3.u32;
  const uint32_t out_addr = ctx.r4.u32;
  const uint32_t key_addr = ctx.r5.u32;
  static std::atomic<int> s_aes_state{0};  // 0: untested, 1: testing, 2: verified, -1: fallback
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !HostHasArmv8Aes() ||
      s_aes_state.load(std::memory_order_relaxed) < 0 ||
      !IsContiguousGuest(in_addr, 16u) || !IsContiguousGuest(out_addr, 16u) ||
      !IsContiguousGuest(key_addr, 484u)) {
    __imp__sub_8286AF60(ctx, base);
    return;
  }
  const uint32_t nr = LoadBE32(base, key_addr + 480u);
  if (nr < 2u || nr > 14u) {
    __imp__sub_8286AF60(ctx, base);
    return;
  }

  const int state = s_aes_state.load(std::memory_order_acquire);
  if (state == 0) [[unlikely]] {
    int expected = 0;
    if (s_aes_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
      uint8_t in_copy[16];
      uint8_t hw_out[16];
      std::memcpy(in_copy, REX_RAW_ADDR(in_addr), sizeof(in_copy));
      HwAesDecryptBlock(in_copy, hw_out, REX_RAW_ADDR(key_addr + 240u), nr);
      __imp__sub_8286AF60(ctx, base);
      if (std::memcmp(hw_out, REX_RAW_ADDR(out_addr), sizeof(hw_out)) == 0) {
        s_aes_state.store(2, std::memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, "HashCity",
                            "hot-hook: sub_8286AF60 ARMv8 HW AES verified (Nr=%u)", nr);
      } else {
        s_aes_state.store(-1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_WARN, "HashCity",
                            "hot-hook: sub_8286AF60 HW AES mismatch (Nr=%u), using PPC fallback", nr);
      }
      return;
    }
    __imp__sub_8286AF60(ctx, base);
    return;
  }
  if (state != 2) [[unlikely]] {
    __imp__sub_8286AF60(ctx, base);
    return;
  }

  HwAesDecryptBlock(REX_RAW_ADDR(in_addr), REX_RAW_ADDR(out_addr), REX_RAW_ADDR(key_addr + 240u), nr);
  ctx.r3.s64 = 1;
}
#endif

// ---------------------------------------------------------------------------
// 14. 12-Byte Range Table Linear Lookup (sub_82173D78)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_82173D78) {
  const uint32_t table_ptr = ctx.r3.u32;
  const uint32_t addr = ctx.r4.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(table_ptr, 4u)) {
    __imp__sub_82173D78(ctx, base);
    return;
  }
  const int32_t count =
      int32_t(uint32_t(LoadBE16(base, table_ptr + 0u)) + uint32_t(LoadBE16(base, table_ptr + 2u)));
  if (count <= 0) {
    ctx.r3.s64 = -1;
    return;
  }
  if (!IsContiguousGuest(table_ptr + 4u, uint32_t(count) * 12u)) {
    __imp__sub_82173D78(ctx, base);
    return;
  }
  const uint8_t* raw = REX_RAW_ADDR(table_ptr + 4u);
  for (int32_t i = 0; i < count; ++i) {
    const uint8_t* entry = raw + uint64_t(i) * 12u;
    uint32_t start_be, size_be;
    std::memcpy(&start_be, entry + 0u, 4);
    std::memcpy(&size_be, entry + 8u, 4);
    const uint32_t start = __builtin_bswap32(start_be);
    if (addr >= start && addr < uint32_t(start + __builtin_bswap32(size_be))) {
      ctx.r3.u64 = uint32_t(i);
      return;
    }
  }
  ctx.r3.s64 = -1;
}

// ---------------------------------------------------------------------------
// 15. CRT String-Stream Wrapper via memchr (sub_829FFBC8)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_829FFBC8) {
  const uint32_t fn_addr = ctx.r3.u32;
  const uint32_t str = ctx.r4.u32;
  const uint32_t arg1 = ctx.r5.u32;
  const uint32_t arg2 = ctx.r6.u32;
  const uint32_t arg3 = ctx.r7.u32;
  const uint32_t saved_sp = ctx.r1.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || str == 0u || arg1 == 0u ||
      !IsContiguousGuest(str, 1u) || !IsContiguousGuest(saved_sp - 128u, 128u)) {
    __imp__sub_829FFBC8(ctx, base);
    return;
  }
  const uint64_t limit = (str < 0xE0000000u) ? (0xE0000000ull - str) : (0x100000000ull - str);
  const size_t scan_max = size_t(std::min<uint64_t>(limit, 1ull << 24));
  const uint8_t* start = REX_RAW_ADDR(str);
  const void* nul = std::memchr(start, 0, scan_max);
  if (nul == nullptr) {
    __imp__sub_829FFBC8(ctx, base);
    return;
  }
  PPCFunc* fn = nullptr;
  if (uint32_t(fn_addr - REX_CODE_BASE) < REX_CODE_SIZE + REX_THUNK_RESERVE_SIZE) [[likely]] {
    fn = REX_LOOKUP_FUNC(base, fn_addr);
  }
  if (!fn) {
    fn = rex::runtime::ResolveIndirectFunction(fn_addr);
  }
  if (!fn) {
    __imp__sub_829FFBC8(ctx, base);
    return;
  }

  const size_t len = static_cast<size_t>(static_cast<const uint8_t*>(nul) - start);
  const uint64_t saved_lr = ctx.lr;
  const uint32_t sp = saved_sp - 128u;
  StoreBE32(base, sp, saved_sp);
  ctx.r1.u32 = sp;

  StoreBE32(base, sp + 80u, str);
  StoreBE32(base, sp + 84u, uint32_t(std::min<size_t>(len, 0x7FFFFFFFu)));
  StoreBE32(base, sp + 88u, str);
  StoreBE32(base, sp + 92u, 73u);

  ctx.r3.u64 = sp + 80u;
  ctx.r4.u64 = arg1;
  ctx.r5.u64 = arg2;
  ctx.r6.u64 = arg3;
  ctx.lr = 0x829FFC80u;
  fn(ctx, base);

  ctx.r1.u32 = saved_sp;
  ctx.lr = saved_lr;
}

// ---------------------------------------------------------------------------
// 16. RAGE fiStream::Gets & Line Normalizer Chain
//     (sub_8285B3F0, sub_8285B490, sub_821B5240, sub_821B52F0)
// ---------------------------------------------------------------------------
namespace {

inline bool FastFiStreamGets(PPCContext& ctx, uint8_t* base, uint32_t dst, int32_t max_len,
                             uint32_t stream, uint32_t& out_len) {
  const uint32_t saved_sp = ctx.r1.u32;
  if (max_len <= 0 || !IsContiguousGuest(dst, uint32_t(max_len)) ||
      !IsContiguousGuest(stream, 24u) || !IsContiguousGuest(saved_sp - 128u, 128u)) {
    return false;
  }
  const int32_t limit = max_len - 1;
  uint8_t* dst_raw = REX_RAW_ADDR(dst);
  uint32_t written = 0;

  while (int32_t(written) < limit) {
    const int32_t pos = int32_t(LoadBE32(base, stream + 16u));
    const int32_t end = int32_t(LoadBE32(base, stream + 20u));
    if (pos < end) {
      const uint32_t buf_addr = LoadBE32(base, stream + 8u);
      const uint32_t avail = uint32_t(end - pos);
      const uint32_t chunk = std::min(avail, uint32_t(limit - int32_t(written)));
      if (pos >= 0 && IsContiguousGuest(buf_addr + uint32_t(pos), chunk)) {
        const uint8_t* src = REX_RAW_ADDR(buf_addr + uint32_t(pos));
        const void* nl = std::memchr(src, '\n', chunk);
        if (nl != nullptr) {
          const uint32_t copy_n = uint32_t(static_cast<const uint8_t*>(nl) - src) + 1u;
          std::memcpy(dst_raw + written, src, copy_n);
          StoreBE32(base, stream + 16u, uint32_t(pos + int32_t(copy_n)));
          written += copy_n;
          break;
        }
        std::memcpy(dst_raw + written, src, chunk);
        StoreBE32(base, stream + 16u, uint32_t(pos + int32_t(chunk)));
        written += chunk;
      } else {
        const uint8_t c = LoadBE8(base, buf_addr + uint32_t(pos));
        StoreBE32(base, stream + 16u, uint32_t(pos + 1));
        dst_raw[written++] = c;
        if (c == 10u) break;
      }
    } else {
      const uint64_t saved_lr = ctx.lr;
      const uint32_t sp = saved_sp - 128u;
      StoreBE32(base, sp, saved_sp);
      ctx.r1.u32 = sp;
      ctx.r3.u64 = stream;
      ctx.r4.u64 = sp + 80u;
      ctx.r5.s64 = 1;
      ctx.lr = 0x8285B448u;
      __imp__sub_8285AD08(ctx, base);
      const int32_t got = ctx.r3.s32;
      const uint8_t ch = LoadBE8(base, sp + 80u);
      ctx.r1.u32 = saved_sp;
      ctx.lr = saved_lr;
      if (got != 1) break;
      dst_raw[written++] = ch;
      if (ch == 10u) break;
    }
  }
  dst_raw[written] = 0u;
  out_len = written;
  return true;
}

inline bool FastFiStreamGetsTrimmed(PPCContext& ctx, uint8_t* base, uint32_t dst, int32_t max_len,
                                    uint32_t stream, uint32_t& out_len) {
  uint32_t len = 0;
  if (!FastFiStreamGets(ctx, base, dst, max_len, stream, len)) {
    return false;
  }
  if (len != 0u) {
    uint8_t* dst_raw = REX_RAW_ADDR(dst);
    while (len > 0u && static_cast<int8_t>(dst_raw[len - 1u]) <= 32) {
      --len;
    }
    dst_raw[len] = 0u;
  }
  out_len = len;
  return true;
}

inline bool FastReadLine(PPCContext& ctx, uint8_t* base, uint32_t stream, uint32_t dst,
                         int32_t max_len, uint32_t& out_ok) {
  uint32_t len = 0;
  if (!FastFiStreamGetsTrimmed(ctx, base, dst, max_len - 1, stream, len)) {
    return false;
  }
  if (len == 0u) {
    const uint32_t saved_sp = ctx.r1.u32;
    if (!IsContiguousGuest(saved_sp - 128u, 128u)) return false;
    const uint64_t saved_lr = ctx.lr;
    const uint32_t sp = saved_sp - 128u;
    StoreBE32(base, sp, saved_sp);
    ctx.r1.u32 = sp;
    ctx.r3.u64 = stream;
    ctx.lr = 0x821B527Cu;
    __imp__sub_8285A880(ctx, base);
    const int32_t pos_a = ctx.r3.s32;
    ctx.r3.u64 = stream;
    ctx.lr = 0x821B5288u;
    __imp__sub_8285A890(ctx, base);
    const int32_t pos_b = ctx.r3.s32;
    ctx.r1.u32 = saved_sp;
    ctx.lr = saved_lr;
    if (pos_a >= pos_b) {
      out_ok = 0u;
      return true;
    }
  } else {
    uint8_t* dst_raw = REX_RAW_ADDR(dst);
    for (uint32_t i = 0; i < len; ++i) {
      const uint8_t c = dst_raw[i];
      if (c == 0u) {
        out_ok = 1u;
        return true;
      }
      if (c == 10u) {
        dst_raw[i] = 0u;
        out_ok = 1u;
        return true;
      }
      if (c == 13u) {
        dst_raw[i] = 0u;
      }
    }
    dst_raw[len] = 0u;
  }
  out_ok = 1u;
  return true;
}

}  // namespace

REX_HOOK_RAW(sub_8285B3F0) {
  uint32_t len = 0;
  if (!REXCVAR_GET(gta4_native_hot_hooks) ||
      !FastFiStreamGets(ctx, base, ctx.r3.u32, ctx.r4.s32, ctx.r5.u32, len)) {
    __imp__sub_8285B3F0(ctx, base);
    return;
  }
  ctx.r3.u64 = len;
}

REX_HOOK_RAW(sub_8285B490) {
  uint32_t len = 0;
  if (!REXCVAR_GET(gta4_native_hot_hooks) ||
      !FastFiStreamGetsTrimmed(ctx, base, ctx.r3.u32, ctx.r4.s32, ctx.r5.u32, len)) {
    __imp__sub_8285B490(ctx, base);
    return;
  }
  ctx.r3.u64 = len;
}

REX_HOOK_RAW(sub_821B5240) {
  uint32_t ok = 0;
  if (!REXCVAR_GET(gta4_native_hot_hooks) ||
      !FastReadLine(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.s32, ok)) {
    __imp__sub_821B5240(ctx, base);
    return;
  }
  ctx.r3.u64 = ok;
}

REX_HOOK_RAW(sub_821B52F0) {
  constexpr uint32_t kLineBuf = static_cast<uint32_t>(-2102198272) - 3160u;  // 0x82B3F3A8u
  const bool normalize = (ctx.r4.u32 & 0xFFu) != 0u;
  uint32_t ok = 0;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(kLineBuf, 1024u) ||
      !FastReadLine(ctx, base, ctx.r3.u32, kLineBuf, 1024, ok)) {
    __imp__sub_821B52F0(ctx, base);
    return;
  }
  if ((ok & 0xFFu) == 0u) {
    ctx.r3.s64 = 0;
    return;
  }
  uint8_t* raw = REX_RAW_ADDR(kLineBuf);
  if (raw[0] != 0u && normalize) {
    const void* nul = std::memchr(raw, 0, 1024);
    const size_t slen = nul ? static_cast<size_t>(static_cast<const uint8_t*>(nul) - raw) : 1023u;
    size_t i = 0;
    const int8x16_t v_zero = vdupq_n_s8(0);
    const int8x16_t v_space_s8 = vdupq_n_s8(32);
    const uint8x16_t v_comma = vdupq_n_u8(44);
    const uint8x16_t v_space = vdupq_n_u8(32);
    for (; i + 16 <= slen; i += 16) {
      const uint8x16_t u = vld1q_u8(raw + i);
      const int8x16_t s = vreinterpretq_s8_u8(u);
      const uint8x16_t ctrl = vandq_u8(vcgeq_s8(s, v_zero), vcltq_s8(s, v_space_s8));
      const uint8x16_t mask = vorrq_u8(ctrl, vceqq_u8(u, v_comma));
      vst1q_u8(raw + i, vbslq_u8(mask, v_space, u));
    }
    for (; i < slen; ++i) {
      const int8_t c = static_cast<int8_t>(raw[i]);
      if ((c >= 0 && c < 32) || raw[i] == 44u) {
        raw[i] = 32u;
      }
    }
  }
  size_t off = 0;
  while (raw[off] == 32u) {
    ++off;
  }
  ctx.r3.u64 = kLineBuf + uint32_t(off);
}

// ---------------------------------------------------------------------------
// 17. XAudio2 96-Voice Cursor Advancer (sub_82931D98)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_82931D98) {
  const uint32_t dt_u32 = ctx.r3.u32;
  const uint32_t state = ctx.r4.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || state == 0u ||
      !IsContiguousGuest(state, 10852u + 96u * 32u)) {
    __imp__sub_82931D98(ctx, base);
    return;
  }

  const float dt_f = float(double(int64_t(uint64_t(dt_u32))));
  uint8_t* flags = REX_RAW_ADDR(state);
  const uint8x16_t v_one = vdupq_n_u8(1u);

  for (int i = 0; i < 96; i += 16) {
    const uint8x16_t f = vld1q_u8(flags + i);
    if (vmaxvq_u8(vandq_u8(f, v_one)) == 0u) continue;
    for (int k = 0; k < 16; ++k) {
      const uint32_t idx = uint32_t(i + k);
      const uint8_t fl = flags[idx];
      if ((fl & 1u) == 0u) continue;
      if ((fl & 8u) == 0u) {
        flags[idx] = fl | 8u;
        continue;
      }
      const uint32_t va = state + 96u + idx * 112u;
      if ((LoadBE8(base, va + 24u) & 0x20u) != 0u) continue;
      const uint32_t vb = state + 10852u + idx * 32u;
      const uint32_t mode = LoadBE32(base, vb + 12u) >> 30;
      if (mode != 0u && mode != 2u) continue;

      const float pitch = LoadBEF32(base, va + 0u);
      const double prod = double(float(double(dt_f) * double(pitch)));
      const int32_t delta = std::isnan(prod)
                                ? int32_t(0x80000000u)
                                : (prod > double(INT32_MAX))
                                      ? INT32_MAX
                                      : (prod < double(INT32_MIN)) ? INT32_MIN : int32_t(prod);
      const uint32_t packed = LoadBE32(base, vb + 4u);
      const int32_t cur = int32_t(packed) >> 3;
      uint32_t next = uint32_t(cur) + uint32_t(delta);
      const uint32_t end_pos = LoadBE32(base, vb - 4u);
      if (next >= end_pos) {
        const int32_t loop_start = int32_t(LoadBE32(base, vb + 0u));
        if (loop_start == -1) {
          next = 0xFFFFFFFFu;
        } else {
          const uint32_t loop_len = end_pos - uint32_t(loop_start);
          next = (loop_len == 0u)
                     ? uint32_t(loop_start)
                     : (((next - uint32_t(loop_start)) % loop_len) + uint32_t(loop_start));
        }
      }
      StoreBE32(base, vb + 4u, ((next << 3) & 0xFFFFFFF8u) | (packed & 7u));
    }
  }
}

// ---------------------------------------------------------------------------
// 18. grcEffect::SetTexture + NEON 12-Word SamplerState Fast-Diff (sub_828E0048)
// ---------------------------------------------------------------------------
extern "C" void LibertyFast_sub_828E0048(PPCContext& ctx, uint8_t* base) {
  constexpr uint32_t kDevicePtrAddr = static_cast<uint32_t>(-2095316992) + 8868u;
  constexpr uint32_t kDefaultStatesAddr =
      static_cast<uint32_t>(-2102329344) + static_cast<uint32_t>(-11700);
  constexpr uint32_t kCachedStatesBase = static_cast<uint32_t>(-2095316992) + 22672u;
  constexpr uint32_t kSetterOffsetsAddr =
      static_cast<uint32_t>(-2102329344) + static_cast<uint32_t>(-10048);

  const uint32_t stage = ctx.r3.u32;
  const uint32_t owner = ctx.r4.u32;
  const int32_t override_count = ctx.r5.s32;
  const uint32_t overrides_ptr = ctx.r6.u32;
  const uint32_t saved_sp = ctx.r1.u32;

  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(kDevicePtrAddr, 4u) ||
      !IsContiguousGuest(saved_sp - 208u, 208u)) {
    __imp__sub_828E0048(ctx, base);
    return;
  }

  const uint64_t sh = uint64_t(stage) + 32ull;
  const uint64_t dirty_mask = (sh & 0x40ull) ? 0ull : (0x8000000000000000ull >> (sh & 0x7Full));

  if (owner == 0u) {
    const uint64_t saved_lr = ctx.lr;
    const uint32_t dev = LoadBE32(base, kDevicePtrAddr);
    const uint32_t sp = saved_sp - 208u;
    StoreBE32(base, sp, saved_sp);
    ctx.r1.u32 = sp;
    ctx.r3.u64 = dev;
    ctx.r4.u64 = stage;
    ctx.r5.u64 = 0;
    ctx.r6.u64 = dirty_mask;
    ctx.lr = 0x828E0090u;
    sub_82A44B78(ctx, base);
    ctx.r1.u32 = saved_sp;
    ctx.lr = saved_lr;
    return;
  }

  if (stage >= 256u || !IsContiguousGuest(owner, 4u) ||
      !IsContiguousGuest(kDefaultStatesAddr, 52u) ||
      !IsContiguousGuest(kCachedStatesBase + stage * 52u, 52u) ||
      !IsContiguousGuest(kSetterOffsetsAddr, 48u)) {
    __imp__sub_828E0048(ctx, base);
    return;
  }

  alignas(16) uint32_t desired_be[13];
  std::memcpy(desired_be, REX_RAW_ADDR(kDefaultStatesAddr), 52u);
  if (override_count > 0) {
    if (override_count > 32 || !IsContiguousGuest(overrides_ptr, uint32_t(override_count) * 8u)) {
      __imp__sub_828E0048(ctx, base);
      return;
    }
    const uint8_t* ov = REX_RAW_ADDR(overrides_ptr);
    for (int32_t i = 0; i < override_count; ++i) {
      uint32_t idx_be, val_be;
      std::memcpy(&idx_be, ov + uint64_t(i) * 8u, 4);
      std::memcpy(&val_be, ov + uint64_t(i) * 8u + 4u, 4);
      const uint32_t idx = __builtin_bswap32(idx_be);
      if (idx >= 13u) {
        __imp__sub_828E0048(ctx, base);
        return;
      }
      desired_be[idx] = val_be;
    }
  }

  const uint32_t vtable = LoadBE32(base, owner);
  if (!IsContiguousGuest(vtable + 60u, 4u)) {
    __imp__sub_828E0048(ctx, base);
    return;
  }
  const uint32_t get_tex_addr = LoadBE32(base, vtable + 60u);
  PPCFunc* get_tex_fn = nullptr;
  if (uint32_t(get_tex_addr - REX_CODE_BASE) < REX_CODE_SIZE + REX_THUNK_RESERVE_SIZE) [[likely]] {
    get_tex_fn = REX_LOOKUP_FUNC(base, get_tex_addr);
  }
  if (!get_tex_fn) {
    get_tex_fn = rex::runtime::ResolveIndirectFunction(get_tex_addr);
  }
  if (!get_tex_fn) {
    __imp__sub_828E0048(ctx, base);
    return;
  }

  const uint64_t saved_lr = ctx.lr;
  const uint32_t sp = saved_sp - 208u;
  StoreBE32(base, sp, saved_sp);
  ctx.r1.u32 = sp;

  const uint32_t dev_at_entry = LoadBE32(base, kDevicePtrAddr);
  ctx.r3.u64 = owner;
  ctx.lr = 0x828E00B4u;
  get_tex_fn(ctx, base);
  const uint64_t tex_handle = ctx.r3.u64;

  ctx.r3.u64 = dev_at_entry;
  ctx.r4.u64 = stage;
  ctx.r5.u64 = tex_handle;
  ctx.r6.u64 = dirty_mask;
  ctx.lr = 0x828E00D8u;
  sub_82A44B78(ctx, base);

  uint8_t* cached_raw = REX_RAW_ADDR(kCachedStatesBase + stage * 52u);
  alignas(16) uint32_t cached_be[12];
  std::memcpy(cached_be, cached_raw, 48u);

  const uint32x4_t eq0 = vceqq_u32(vld1q_u32(cached_be + 0), vld1q_u32(desired_be + 0));
  const uint32x4_t eq1 = vceqq_u32(vld1q_u32(cached_be + 4), vld1q_u32(desired_be + 4));
  const uint32x4_t eq2 = vceqq_u32(vld1q_u32(cached_be + 8), vld1q_u32(desired_be + 8));
  if (vminvq_u32(vandq_u32(vandq_u32(eq0, eq1), eq2)) != 0xFFFFFFFFu) {
    for (uint32_t i = 0; i < 12u; ++i) {
      if (cached_be[i] == desired_be[i]) continue;
      std::memcpy(cached_raw + i * 4u, &desired_be[i], 4u);
      const uint32_t dev = LoadBE32(base, kDevicePtrAddr);
      const uint32_t setter_off = LoadBE32(base, kSetterOffsetsAddr + i * 4u);
      const uint32_t setter_slot = dev + setter_off + 468u;
      const uint32_t setter_addr = LoadBE32(base, setter_slot);
      StoreBE32(base, sp + 80u, dev);
      PPCFunc* setter_fn = nullptr;
      if (uint32_t(setter_addr - REX_CODE_BASE) < REX_CODE_SIZE + REX_THUNK_RESERVE_SIZE)
          [[likely]] {
        setter_fn = REX_LOOKUP_FUNC(base, setter_addr);
      }
      if (!setter_fn) {
        setter_fn = rex::runtime::ResolveIndirectFunction(setter_addr);
      }
      if (setter_fn) {
        ctx.r3.u64 = dev;
        ctx.r4.u64 = stage;
        ctx.r5.u64 = __builtin_bswap32(desired_be[i]);
        ctx.lr = 0x828E0188u;
        setter_fn(ctx, base);
      }
    }
  }

  ctx.r1.u32 = saved_sp;
  ctx.lr = saved_lr;
}

// ---------------------------------------------------------------------------
// 19. RAGE 16-bit PCM Resampler #2 + O(1) Mute-Skip (sub_821A47C0)
// ---------------------------------------------------------------------------
namespace {

inline bool RunNativeResampler2(uint8_t* base, uint32_t state_ptr, bool muted) noexcept {
  if (!IsContiguousGuest(state_ptr, 64u)) return false;
  const uint8_t ch_stride = LoadBE8(base, state_ptr + 13u);
  if (ch_stride == 0u) return false;

  const uint32_t src_base = LoadBE32(base, state_ptr + 0u);
  const uint32_t max_src = LoadBE32(base, state_ptr + 4u);
  const uint32_t src_frames = LoadBE32(base, state_ptr + 8u);
  const uint32_t dst_base = LoadBE32(base, state_ptr + 20u);
  const uint32_t max_dst = LoadBE32(base, state_ptr + 24u);
  const uint32_t dst_samples = LoadBE32(base, state_ptr + 28u);

  const int32_t dst_rem_init = int32_t(max_dst - dst_samples);
  const int32_t src_rem_init = int32_t(max_src - src_frames);
  if (dst_rem_init <= 0 || src_rem_init <= 0) return false;

  const float cur_gain = LoadBEF32(base, state_ptr + 36u);
  const float target_gain = LoadBEF32(base, state_ptr + 40u);
  const float pitch = LoadBEF32(base, state_ptr + 44u);
  const float phase_f = LoadBEF32(base, state_ptr + 48u);
  float prev_sample = LoadBEF32(base, state_ptr + 52u);

  constexpr uint32_t kBaseB = static_cast<uint32_t>(-2113142784);  // 0x820C0000u
  const double two_p32 = 4294967296.0;
  const double step_d = double(pitch) * two_p32;
  const double pos_d = double(phase_f) * two_p32;
  if (std::isnan(step_d) || std::isnan(pos_d) ||
      step_d <= 0.0 ||
      step_d > double(std::numeric_limits<int64_t>::max() / 4) ||
      pos_d < double(std::numeric_limits<int64_t>::min() / 2) ||
      pos_d > double(std::numeric_limits<int64_t>::max() / 2)) {
    return false;
  }

  const int64_t step64 = static_cast<int64_t>(step_d);
  int64_t pos64 = static_cast<int64_t>(pos_d);
  if (step64 <= 0) return false;

  const uint32_t src_ptr = src_base + src_frames * uint32_t(ch_stride) * 2u;
  uint32_t dst_ptr = dst_base + dst_samples * 4u;
  if (!IsContiguousGuest(src_ptr, uint32_t(src_rem_init) * 2u) ||
      !IsContiguousGuest(dst_ptr, uint32_t(dst_rem_init) * 4u)) {
    return false;
  }

  const double scale_const = LoadBEF64(base, kBaseB - 4840u);
  const double inv_2p32 = scale_const / two_p32;
  const float inv_32768 = LoadBEF32(base, kBaseB - 4924u);
  const float dg = float(double(float(double(target_gain) - double(cur_gain))) / double(float(dst_rem_init)));
  float gain = cur_gain;
  int32_t dst_rem = dst_rem_init;

  const int64_t limit = int64_t(src_rem_init - 1);
  int64_t idx = 0;

  if (muted) {
    int32_t zero_count = 0;
    if (pos64 < 0 && dst_rem > 0) {
      const int64_t n1 = std::min<int64_t>(dst_rem, (-pos64 + step64 - 1) / step64);
      pos64 += n1 * step64;
      dst_rem -= int32_t(n1);
      gain += float(n1) * dg;
      zero_count += int32_t(n1);
    }
    idx = (pos64 >> 32) - (pos64 >> 63);
    if (idx < limit && dst_rem > 0) {
      const int64_t target_pos = limit << 32;
      const int64_t n2 = std::min<int64_t>(dst_rem, (target_pos - pos64 + step64 - 1) / step64);
      pos64 += n2 * step64;
      dst_rem -= int32_t(n2);
      gain += float(n2) * dg;
      zero_count += int32_t(n2);
      idx = pos64 >> 32;
    }
    if (zero_count > 0) {
      std::memset(REX_RAW_ADDR(dst_ptr), 0, uint32_t(zero_count) * 4u);
      dst_ptr += uint32_t(zero_count) * 4u;
    }
  } else {
    const uint8_t* src_raw = REX_RAW_ADDR(src_ptr);
    constexpr float kInv2p31 = 1.0f / 2147483648.0f;
    if (pos64 < 0 && dst_rem > 0) {
      uint16_t w_first;
      std::memcpy(&w_first, src_raw, 2);
      const float s1 = float(int16_t(__builtin_bswap16(w_first))) * inv_32768;
      do {
        const float t = float(uint32_t(pos64) >> 1) * kInv2p31;
        const float out = s1 * (t * gain) + prev_sample * ((-t) * gain) + prev_sample * gain;
        StoreBEF32(base, dst_ptr, out);
        dst_ptr += 4u;
        pos64 += step64;
        gain += dg;
        --dst_rem;
      } while (pos64 < 0 && dst_rem > 0);
    }

    idx = (pos64 >> 32) - (pos64 >> 63);
    if (idx < limit && dst_rem > 0) {
      const float32x4_t v_inv32768 = vdupq_n_f32(inv_32768);
      const float32x4_t v_inv2p31 = vdupq_n_f32(kInv2p31);
      const float dg4 = 4.0f * dg;
      while (dst_rem >= 4 && ((pos64 + 3 * step64) >> 32) < limit) {
        int32_t a0[4];
        int32_t a1[4];
        uint32_t fr[4];
        int64_t p = pos64;
        for (int k = 0; k < 4; ++k) {
          const int64_t ik = p >> 32;
          const uint8_t* sp = src_raw + ik * 2;
          uint16_t w0, w1;
          std::memcpy(&w0, sp, 2);
          std::memcpy(&w1, sp + 2, 2);
          a0[k] = int16_t(__builtin_bswap16(w0));
          a1[k] = int16_t(__builtin_bswap16(w1));
          fr[k] = uint32_t(p) >> 1;
          p += step64;
        }
        const float g_arr[4] = {gain, gain + dg, gain + 2.0f * dg, gain + 3.0f * dg};
        const float32x4_t s0_v = vmulq_f32(vcvtq_f32_s32(vld1q_s32(a0)), v_inv32768);
        const float32x4_t s1_v = vmulq_f32(vcvtq_f32_s32(vld1q_s32(a1)), v_inv32768);
        const float32x4_t t_v = vmulq_f32(vcvtq_f32_u32(vld1q_u32(fr)), v_inv2p31);
        const float32x4_t g_v = vld1q_f32(g_arr);
        const float32x4_t out_v =
            vfmaq_f32(vmulq_f32(s0_v, g_v), vsubq_f32(s1_v, s0_v), vmulq_f32(t_v, g_v));
        StoreBEVecF32(base, dst_ptr, out_v);
        dst_ptr += 16u;
        dst_rem -= 4;
        pos64 = p;
        gain += dg4;
      }
      idx = pos64 >> 32;
      while (idx < limit && dst_rem > 0) {
        const uint8_t* sp = src_raw + idx * 2;
        uint16_t w0, w1;
        std::memcpy(&w0, sp, 2);
        std::memcpy(&w1, sp + 2, 2);
        const float s0 = float(int16_t(__builtin_bswap16(w0))) * inv_32768;
        const float s1 = float(int16_t(__builtin_bswap16(w1))) * inv_32768;
        const float t = float(uint32_t(pos64) >> 1) * kInv2p31;
        const float out = s1 * (t * gain) + s0 * ((-t) * gain) + s0 * gain;
        StoreBEF32(base, dst_ptr, out);
        dst_ptr += 4u;
        pos64 += step64;
        gain += dg;
        --dst_rem;
        idx = pos64 >> 32;
      }
    }
  }

  if (dst_rem != 0) {
    if (idx == limit) {
      prev_sample = float(LoadBES16(base, src_ptr + uint32_t(limit) * 2u)) * inv_32768;
      StoreBEF32(base, state_ptr + 52u, prev_sample);
      ++idx;
    } else if (idx > int64_t(src_rem_init)) {
      pos64 += (idx - int64_t(src_rem_init)) << 32;
    }
  }

  StoreBEF32(base, state_ptr + 36u, gain);
  pos64 -= (idx << 32);
  const uint32_t stride_bytes = uint32_t(ch_stride) << 1;
  const uint32_t src_frames_new =
      (src_ptr + uint32_t(idx * 2) - src_base) / stride_bytes;
  StoreBE32(base, state_ptr + 8u, src_frames_new < max_src ? src_frames_new : max_src);

  const uint32_t dst_samples_new = (dst_ptr - dst_base) >> 2;
  StoreBE32(base, state_ptr + 28u, dst_samples_new < max_dst ? dst_samples_new : max_dst);
  StoreBEF32(base, state_ptr + 48u, float(double(pos64) * inv_2p32));
  return true;
}

}  // namespace

REX_HOOK_RAW(sub_821A47C0) {
  static std::atomic<int> s_resamp2_state{0};
  const uint32_t state_ptr = ctx.r3.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || s_resamp2_state.load(std::memory_order_relaxed) < 0) {
    __imp__sub_821A47C0(ctx, base);
    return;
  }

  const bool muted = g_liberty_libmain_audio_muted.load(std::memory_order_relaxed);
  if (!muted && s_resamp2_state.load(std::memory_order_acquire) == 0) [[unlikely]] {
    if (!IsContiguousGuest(state_ptr, 64u)) {
      __imp__sub_821A47C0(ctx, base);
      return;
    }
    const uint32_t dst_base = LoadBE32(base, state_ptr + 20u);
    const uint32_t max_dst = LoadBE32(base, state_ptr + 24u);
    const uint32_t dst_samples = LoadBE32(base, state_ptr + 28u);
    const int32_t dst_rem = int32_t(max_dst - dst_samples);
    const uint32_t dst_ptr = dst_base + dst_samples * 4u;
    if (dst_rem > 0 && IsContiguousGuest(dst_ptr, uint32_t(dst_rem) * 4u)) {
      uint8_t orig_state[64];
      std::vector<uint8_t> orig_dst(uint32_t(dst_rem) * 4u);
      std::memcpy(orig_state, REX_RAW_ADDR(state_ptr), 64u);
      std::memcpy(orig_dst.data(), REX_RAW_ADDR(dst_ptr), orig_dst.size());

      if (RunNativeResampler2(base, state_ptr, false)) {
        uint8_t neon_state[64];
        std::vector<uint8_t> neon_dst(orig_dst.size());
        std::memcpy(neon_state, REX_RAW_ADDR(state_ptr), 64u);
        std::memcpy(neon_dst.data(), REX_RAW_ADDR(dst_ptr), neon_dst.size());

        std::memcpy(REX_RAW_ADDR(state_ptr), orig_state, 64u);
        std::memcpy(REX_RAW_ADDR(dst_ptr), orig_dst.data(), orig_dst.size());
        __imp__sub_821A47C0(ctx, base);

        auto load_u32_be = [](const uint8_t* p) {
          uint32_t v;
          std::memcpy(&v, p, 4);
          return __builtin_bswap32(v);
        };
        auto load_f32_be = [&](const uint8_t* p) {
          uint32_t bits = load_u32_be(p);
          float f;
          std::memcpy(&f, &bits, 4);
          return f;
        };
        float max_err = 0.0f;
        for (int off : {36, 48, 52}) {
          max_err = std::max(max_err,
                             std::fabs(load_f32_be(neon_state + off) -
                                       load_f32_be(REX_RAW_ADDR(state_ptr + uint32_t(off)))));
        }
        const uint32_t out_n = LoadBE32(base, state_ptr + 28u) - dst_samples;
        for (uint32_t i = 0; i < out_n && i < uint32_t(dst_rem); ++i) {
          max_err = std::max(max_err,
                             std::fabs(load_f32_be(neon_dst.data() + i * 4u) -
                                       LoadBEF32(base, dst_ptr + i * 4u)));
        }
        const bool ok_int = (load_u32_be(neon_state + 8u) == LoadBE32(base, state_ptr + 8u)) &&
                            (load_u32_be(neon_state + 28u) == LoadBE32(base, state_ptr + 28u));
        if (ok_int && max_err < 1e-4f) {
          s_resamp2_state.store(1, std::memory_order_release);
          __android_log_print(ANDROID_LOG_INFO, "HashCity",
                              "hot-hook: sub_821A47C0 NEON resampler2 verified (max_err=%.2e)",
                              double(max_err));
        } else {
          s_resamp2_state.store(-1, std::memory_order_release);
          __android_log_print(ANDROID_LOG_WARN, "HashCity",
                              "hot-hook: sub_821A47C0 NEON resampler2 mismatch (ok_int=%d err=%.2e), fallback",
                              int(ok_int), double(max_err));
        }
        return;
      }
    }
  }

  if (!RunNativeResampler2(base, state_ptr, muted)) {
    __imp__sub_821A47C0(ctx, base);
  }
}

// ---------------------------------------------------------------------------
// 20. XAudio2 Freeverb 8-Comb + 4-Allpass DSP + Mute-Skip (sub_82935BD0)
// ---------------------------------------------------------------------------
namespace {

struct ReverbChannelMeta {
  uint8_t* comb_buf[8];
  uint32_t comb_pos[8];
  float lp_state[8];
  uint8_t* ap_buf[4];
  uint32_t ap_pos[4];
  uint32_t comb_pos_ptr;
  uint32_t lp_state_ptr;
  uint32_t ap_pos_ptr;
};

inline bool PrepareReverbMeta(uint8_t* base, uint32_t state, uint32_t desc, uint8_t& ch_count,
                              uint32_t& data_ptr, uint32_t comb_len[8], uint32_t ap_len[4],
                              ReverbChannelMeta ch_meta[8], bool active_flags[8]) noexcept {
  if (state == 0u || desc == 0u || !IsContiguousGuest(state, 80u) ||
      !IsContiguousGuest(desc + 12u, 12u)) {
    return false;
  }
  ch_count = LoadBE8(base, desc + 13u);
  data_ptr = LoadBE32(base, desc + 20u);
  if (ch_count == 0u) return true;
  if (ch_count > 8u || (data_ptr & 0xFu) != 0u ||
      !IsContiguousGuest(data_ptr, uint32_t(ch_count) * 1024u)) {
    return false;
  }

  constexpr uint32_t kR29 = static_cast<uint32_t>(-2113273856) + 5256u;  // 0x820A1488u
  if (!IsContiguousGuest(kR29 - 32u, 48u)) return false;
  for (int j = 0; j < 8; ++j) {
    comb_len[j] = LoadBE32(base, kR29 - 32u + uint32_t(j) * 4u);
    if (comb_len[j] == 0u || comb_len[j] > 4096u || (comb_len[j] & 3u) != 0u) return false;
  }
  for (int a = 0; a < 4; ++a) {
    ap_len[a] = LoadBE32(base, kR29 + uint32_t(a) * 4u);
    if (ap_len[a] == 0u || ap_len[a] > 4096u || (ap_len[a] & 3u) != 0u) return false;
  }

  const uint32_t w_ptr = LoadBE32(base, state + 36u);
  const uint32_t v9_ptr = LoadBE32(base, state + 28u);
  if ((w_ptr & 0xFu) != 0u || !IsContiguousGuest(w_ptr, 16u) || !IsContiguousGuest(v9_ptr, 16u)) {
    return false;
  }

  const uint32_t comb_bufs_arr = LoadBE32(base, state + 8u);
  const uint32_t lp_arr = LoadBE32(base, state + 12u);
  const uint32_t comb_pos_arr = LoadBE32(base, state + 16u);
  const uint32_t ap_bufs_arr = LoadBE32(base, state + 44u);
  const uint32_t ap_pos_arr = LoadBE32(base, state + 48u);
  const uint8_t mask = LoadBE8(base, state + 78u);

  uint32_t active_off = 0;
  for (uint8_t ch = 0; ch < ch_count; ++ch) {
    active_flags[ch] = ((mask & (1u << ch)) != 0u);
    if (!active_flags[ch]) continue;
    if (!IsContiguousGuest(comb_bufs_arr + active_off, 4u) ||
        !IsContiguousGuest(lp_arr + active_off, 4u) ||
        !IsContiguousGuest(comb_pos_arr + active_off, 4u) ||
        !IsContiguousGuest(ap_bufs_arr + active_off, 4u) ||
        !IsContiguousGuest(ap_pos_arr + active_off, 4u)) {
      return false;
    }
    ReverbChannelMeta& m = ch_meta[ch];
    const uint32_t cb_tbl = LoadBE32(base, comb_bufs_arr + active_off);
    m.lp_state_ptr = LoadBE32(base, lp_arr + active_off);
    m.comb_pos_ptr = LoadBE32(base, comb_pos_arr + active_off);
    const uint32_t ab_tbl = LoadBE32(base, ap_bufs_arr + active_off);
    m.ap_pos_ptr = LoadBE32(base, ap_pos_arr + active_off);
    if (!IsContiguousGuest(cb_tbl, 32u) || !IsContiguousGuest(m.lp_state_ptr, 32u) ||
        !IsContiguousGuest(m.comb_pos_ptr, 32u) || !IsContiguousGuest(ab_tbl, 16u) ||
        !IsContiguousGuest(m.ap_pos_ptr, 16u)) {
      return false;
    }
    for (int j = 0; j < 8; ++j) {
      const uint32_t buf_a = LoadBE32(base, cb_tbl + uint32_t(j) * 4u);
      const uint32_t pos = LoadBE32(base, m.comb_pos_ptr + uint32_t(j) * 4u);
      if ((buf_a & 0xFu) != 0u || pos >= comb_len[j] || (pos & 3u) != 0u ||
          !IsContiguousGuest(buf_a, comb_len[j] * 4u)) {
        return false;
      }
      m.comb_buf[j] = REX_RAW_ADDR(buf_a);
      m.comb_pos[j] = pos;
      m.lp_state[j] = LoadBEF32(base, m.lp_state_ptr + uint32_t(j) * 4u);
    }
    for (int a = 0; a < 4; ++a) {
      const uint32_t buf_a = LoadBE32(base, ab_tbl + uint32_t(a) * 4u);
      const uint32_t pos = LoadBE32(base, m.ap_pos_ptr + uint32_t(a) * 4u);
      if ((buf_a & 0xFu) != 0u || pos >= ap_len[a] || (pos & 3u) != 0u ||
          !IsContiguousGuest(buf_a, ap_len[a] * 4u)) {
        return false;
      }
      m.ap_buf[a] = REX_RAW_ADDR(buf_a);
      m.ap_pos[a] = pos;
    }
    active_off += 4u;
  }
  return true;
}

inline void RunNativeFreeverb(uint8_t* base, uint32_t state, uint8_t ch_count, uint32_t data_ptr,
                              const uint32_t comb_len[8], const uint32_t ap_len[4],
                              ReverbChannelMeta ch_meta[8], const bool active_flags[8]) noexcept {
  constexpr uint32_t kR29 = static_cast<uint32_t>(-2113273856) + 5256u;  // 0x820A1488u
  const float32x4_t v_ap_fb = vdupq_n_f32(LoadBEF32(base, static_cast<uint32_t>(-2113929216) + 3444u));
  const float32x4_t v_in_gain = vdupq_n_f32(LoadBEF32(base, kR29 - 76u));
  const float32x4_t v_fb = vdupq_n_f32(LoadBEF32(base, state + 20u));
  const float32x4_t v_wet = vdupq_n_f32(LoadBEF32(base, state + 56u));
  const float32x4_t v_dry = vdupq_n_f32(LoadBEF32(base, state + 60u));
  const float32x4_t v9 = LoadBEVecF32(base, LoadBE32(base, state + 28u) & ~0xFu);
  const float32x4_t wv = LoadBEVecF32(base, LoadBE32(base, state + 36u));

  const float w0 = vgetq_lane_f32(wv, 0);
  const float w1 = vgetq_lane_f32(wv, 1);
  const float w2 = vgetq_lane_f32(wv, 2);
  const float w3 = vgetq_lane_f32(wv, 3);
  const float col0[4] = {w3, w2, w1, w0};
  const float col1[4] = {0.0f, w3, w2, w1};
  const float col2[4] = {0.0f, 0.0f, w3, w2};
  const float col3[4] = {0.0f, 0.0f, 0.0f, w3};
  const float32x4_t c0 = vld1q_f32(col0);
  const float32x4_t c1 = vld1q_f32(col1);
  const float32x4_t c2 = vld1q_f32(col2);
  const float32x4_t c3 = vld1q_f32(col3);

  float32x4_t comb_sum[64];
  for (uint8_t ch = 0; ch < ch_count; ++ch) {
    if (!active_flags[ch]) continue;
    ReverbChannelMeta& m = ch_meta[ch];
    uint8_t* ch_data = REX_RAW_ADDR(data_ptr + uint32_t(ch) * 1024u);

    for (uint32_t b = 0; b < 64u; ++b) {
      const float32x4_t in_v = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(ch_data + b * 16u)));
      const float32x4_t scaled_in = vmulq_f32(in_v, v_in_gain);
      float32x4_t sum = vdupq_n_f32(0.0f);
      for (int j = 0; j < 8; ++j) {
        uint8_t* ptr = m.comb_buf[j] + m.comb_pos[j] * 4u;
        const float32x4_t x = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(ptr)));
        sum = vaddq_f32(sum, x);

        float32x4_t filt = vmulq_laneq_f32(c0, x, 0);
        filt = vfmaq_laneq_f32(filt, c1, x, 1);
        filt = vfmaq_laneq_f32(filt, c2, x, 2);
        filt = vfmaq_laneq_f32(filt, c3, x, 3);

        const float32x4_t v28 = vmulq_n_f32(v9, m.lp_state[j]);
        m.lp_state[j] = vgetq_lane_f32(filt, 3);
        const float32x4_t out = vaddq_f32(vfmaq_f32(v28, filt, v_fb), scaled_in);
        vst1q_u8(ptr, vrev32q_u8(vreinterpretq_u8_f32(out)));

        const uint32_t np = m.comb_pos[j] + 4u;
        m.comb_pos[j] = (np >= comb_len[j]) ? (np - comb_len[j]) : np;
      }
      comb_sum[b] = sum;
    }

    for (int j = 0; j < 8; ++j) {
      StoreBEF32(base, m.lp_state_ptr + uint32_t(j) * 4u, m.lp_state[j]);
      StoreBE32(base, m.comb_pos_ptr + uint32_t(j) * 4u, m.comb_pos[j]);
    }

    for (uint32_t b = 0; b < 64u; ++b) {
      float32x4_t y = comb_sum[b];
      for (int a = 0; a < 4; ++a) {
        uint8_t* ptr = m.ap_buf[a] + m.ap_pos[a] * 4u;
        const float32x4_t d = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(ptr)));
        const float32x4_t new_d = vfmaq_f32(y, d, v_ap_fb);
        y = vsubq_f32(d, y);
        vst1q_u8(ptr, vrev32q_u8(vreinterpretq_u8_f32(new_d)));

        const uint32_t np = m.ap_pos[a] + 4u;
        m.ap_pos[a] = (np >= ap_len[a]) ? (np - ap_len[a]) : np;
      }
      uint8_t* dst_p = ch_data + b * 16u;
      const float32x4_t dry_v = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(dst_p)));
      const float32x4_t out = vfmaq_f32(vmulq_f32(dry_v, v_dry), y, v_wet);
      vst1q_u8(dst_p, vrev32q_u8(vreinterpretq_u8_f32(out)));
    }

    for (int a = 0; a < 4; ++a) {
      StoreBE32(base, m.ap_pos_ptr + uint32_t(a) * 4u, m.ap_pos[a]);
    }
  }
}

}  // namespace

REX_HOOK_RAW(sub_82935BD0) {
  static std::atomic<int> s_reverb_state{0};
  const uint32_t state = ctx.r3.u32;
  const uint32_t desc = ctx.r4.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || s_reverb_state.load(std::memory_order_relaxed) < 0) {
    __imp__sub_82935BD0(ctx, base);
    return;
  }

  uint8_t ch_count = 0;
  uint32_t data_ptr = 0;
  uint32_t comb_len[8]{};
  uint32_t ap_len[4]{};
  ReverbChannelMeta ch_meta[8]{};
  bool active_flags[8]{};
  if (!PrepareReverbMeta(base, state, desc, ch_count, data_ptr, comb_len, ap_len, ch_meta,
                         active_flags)) {
    __imp__sub_82935BD0(ctx, base);
    return;
  }
  if (ch_count == 0u) {
    ctx.r3.s64 = 0;
    return;
  }

  if (g_liberty_libmain_audio_muted.load(std::memory_order_relaxed)) {
    for (uint8_t ch = 0; ch < ch_count; ++ch) {
      if (active_flags[ch]) {
        std::memset(REX_RAW_ADDR(data_ptr + uint32_t(ch) * 1024u), 0, 1024u);
      }
    }
    ctx.r3.s64 = 0;
    return;
  }

  if (s_reverb_state.load(std::memory_order_acquire) == 0) [[unlikely]] {
    bool any_active = false;
    for (uint8_t ch = 0; ch < ch_count; ++ch) {
      if (active_flags[ch]) any_active = true;
    }
    if (any_active) {
      struct SavedCh {
        std::vector<uint8_t> comb[8];
        std::vector<uint8_t> ap[4];
        uint32_t comb_pos[8];
        uint32_t ap_pos[4];
        float lp[8];
      };
      std::vector<uint8_t> orig_audio(uint32_t(ch_count) * 1024u);
      std::memcpy(orig_audio.data(), REX_RAW_ADDR(data_ptr), orig_audio.size());
      SavedCh saved[8]{};
      for (uint8_t ch = 0; ch < ch_count; ++ch) {
        if (!active_flags[ch]) continue;
        for (int j = 0; j < 8; ++j) {
          saved[ch].comb[j].resize(comb_len[j] * 4u);
          std::memcpy(saved[ch].comb[j].data(), ch_meta[ch].comb_buf[j], comb_len[j] * 4u);
          saved[ch].comb_pos[j] = ch_meta[ch].comb_pos[j];
          saved[ch].lp[j] = ch_meta[ch].lp_state[j];
        }
        for (int a = 0; a < 4; ++a) {
          saved[ch].ap[a].resize(ap_len[a] * 4u);
          std::memcpy(saved[ch].ap[a].data(), ch_meta[ch].ap_buf[a], ap_len[a] * 4u);
          saved[ch].ap_pos[a] = ch_meta[ch].ap_pos[a];
        }
      }

      RunNativeFreeverb(base, state, ch_count, data_ptr, comb_len, ap_len, ch_meta, active_flags);
      std::vector<uint8_t> neon_audio(orig_audio.size());
      std::memcpy(neon_audio.data(), REX_RAW_ADDR(data_ptr), neon_audio.size());

      std::memcpy(REX_RAW_ADDR(data_ptr), orig_audio.data(), orig_audio.size());
      for (uint8_t ch = 0; ch < ch_count; ++ch) {
        if (!active_flags[ch]) continue;
        for (int j = 0; j < 8; ++j) {
          std::memcpy(ch_meta[ch].comb_buf[j], saved[ch].comb[j].data(), comb_len[j] * 4u);
          StoreBE32(base, ch_meta[ch].comb_pos_ptr + uint32_t(j) * 4u, saved[ch].comb_pos[j]);
          StoreBEF32(base, ch_meta[ch].lp_state_ptr + uint32_t(j) * 4u, saved[ch].lp[j]);
        }
        for (int a = 0; a < 4; ++a) {
          std::memcpy(ch_meta[ch].ap_buf[a], saved[ch].ap[a].data(), ap_len[a] * 4u);
          StoreBE32(base, ch_meta[ch].ap_pos_ptr + uint32_t(a) * 4u, saved[ch].ap_pos[a]);
        }
      }

      __imp__sub_82935BD0(ctx, base);

      float max_err = 0.0f;
      bool ok_pos = true;
      for (uint8_t ch = 0; ch < ch_count; ++ch) {
        if (!active_flags[ch]) continue;
        for (uint32_t s = 0; s < 256u; ++s) {
          uint32_t nb;
          std::memcpy(&nb, neon_audio.data() + uint32_t(ch) * 1024u + s * 4u, 4);
          nb = __builtin_bswap32(nb);
          float nf;
          std::memcpy(&nf, &nb, 4);
          const float pf = LoadBEF32(base, data_ptr + uint32_t(ch) * 1024u + s * 4u);
          max_err = std::max(max_err, std::fabs(nf - pf));
        }
        for (int j = 0; j < 8; ++j) {
          if (ch_meta[ch].comb_pos[j] != LoadBE32(base, ch_meta[ch].comb_pos_ptr + uint32_t(j) * 4u)) {
            ok_pos = false;
          }
          max_err = std::max(
              max_err, std::fabs(ch_meta[ch].lp_state[j] -
                                 LoadBEF32(base, ch_meta[ch].lp_state_ptr + uint32_t(j) * 4u)));
        }
        for (int a = 0; a < 4; ++a) {
          if (ch_meta[ch].ap_pos[a] != LoadBE32(base, ch_meta[ch].ap_pos_ptr + uint32_t(a) * 4u)) {
            ok_pos = false;
          }
        }
      }
      if (ok_pos && max_err < 1e-4f) {
        s_reverb_state.store(1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, "HashCity",
                            "hot-hook: sub_82935BD0 NEON Freeverb verified (max_err=%.2e)",
                            double(max_err));
      } else {
        s_reverb_state.store(-1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_WARN, "HashCity",
                            "hot-hook: sub_82935BD0 NEON Freeverb mismatch (pos=%d err=%.2e), fallback",
                            int(ok_pos), double(max_err));
      }
      return;
    }
  }

  RunNativeFreeverb(base, state, ch_count, data_ptr, comb_len, ap_len, ch_meta, active_flags);
  ctx.r3.s64 = 0;
}

// ---------------------------------------------------------------------------
// 21. XAudio2 Dynamics Limiter & Compressor + Mute-Skip (sub_82934F00)
// ---------------------------------------------------------------------------
namespace {

inline void FinishCompressorTimer(uint8_t* base) noexcept {
  constexpr uint32_t kTimerAddr = static_cast<uint32_t>(-2095251456) + static_cast<uint32_t>(-14200);
  constexpr uint32_t kCounterAddr = static_cast<uint32_t>(-2095251456) + static_cast<uint32_t>(-14208);
  const uint32_t c = LoadBE32(base, kCounterAddr) + 1u;
  if (c == 1u) {
    StoreBE64(base, kTimerAddr + 16u, 0ull);
    REX_STORE_U8(kTimerAddr + 32u, 0u);
    StoreBE32(base, kCounterAddr, 0u);
  } else {
    REX_STORE_U8(kTimerAddr + 32u, 0u);
    StoreBE32(base, kCounterAddr, c);
  }
}

inline void RunCompressorModeA(uint8_t* base, uint32_t state, uint8_t ch_count, uint32_t data_ptr,
                               uint8_t mask) noexcept {
  const float atk = LoadBEF32(base, state + 644u);
  const float rel = LoadBEF32(base, state + 648u);
  const float thresh = LoadBEF32(base, state + 608u);
  const float makeup = LoadBEF32(base, state + 612u);
  const float eps = LoadBEF32(base, static_cast<uint32_t>(-2113863680) + static_cast<uint32_t>(-17764));
  const float one = LoadBEF32(base, static_cast<uint32_t>(-2113929216) + 3400u);

  alignas(16) float S[276];
  alignas(16) float abs_S[276];
  alignas(16) float out[256];

  for (uint8_t ch = 0; ch < ch_count; ++ch) {
    if ((mask & (1u << ch)) == 0u) continue;
    const uint32_t hist_addr = state + 12u + uint32_t(ch) * 80u;
    const uint32_t ch_addr = data_ptr + uint32_t(ch) * 1024u;
    for (int k = 0; k < 20; ++k) {
      S[k] = LoadBEF32(base, hist_addr + uint32_t(k) * 4u);
    }
    const uint8_t* ch_raw = REX_RAW_ADDR(ch_addr);
    for (int b = 0; b < 64; ++b) {
      const float32x4_t v = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(ch_raw + b * 16)));
      vst1q_f32(S + 20 + b * 4, v);
    }
    for (int i = 0; i < 276; i += 4) {
      vst1q_f32(abs_S + i, vabsq_f32(vld1q_f32(S + i)));
    }
    float env = LoadBEF32(base, state + 492u + uint32_t(ch) * 4u);
    for (int i = 0; i < 256; ++i) {
      const float coeff = (float(abs_S[i + 20] - env) >= 0.0f) ? atk : rel;
      float32x4_t mx = vld1q_f32(abs_S + i);
      mx = vmaxq_f32(mx, vld1q_f32(abs_S + i + 4));
      mx = vmaxq_f32(mx, vld1q_f32(abs_S + i + 8));
      mx = vmaxq_f32(mx, vld1q_f32(abs_S + i + 12));
      mx = vmaxq_f32(mx, vld1q_f32(abs_S + i + 16));
      const float peak = std::max(vmaxvq_f32(mx), abs_S[i + 20]);
      const float one_minus = float(one - coeff);
      env = float(std::fma(double(one_minus), double(env), double(float(peak * coeff))));
      const float denom = (float(env - eps) >= 0.0f) ? env : one;
      float g = float(thresh / denom);
      g = (float(one - g) >= 0.0f) ? g : one;
      g = (float(thresh - env) >= 0.0f) ? one : g;
      out[i] = float(float(g * makeup) * S[i]);
    }
    StoreBEF32(base, state + 492u + uint32_t(ch) * 4u, env);
    for (int k = 0; k < 20; ++k) {
      StoreBEF32(base, hist_addr + uint32_t(k) * 4u, S[256 + k]);
    }
    uint8_t* out_raw = REX_RAW_ADDR(ch_addr);
    for (int b = 0; b < 64; ++b) {
      vst1q_u8(out_raw + b * 16, vrev32q_u8(vreinterpretq_u8_f32(vld1q_f32(out + b * 4))));
    }
  }
}

inline float32x4_t NeonFastLog2Pos(float32x4_t x) noexcept {
  // Fast positive float32 log2 via range reduction into [sqrt(0.5), sqrt(2)].
  const uint32x4_t bits = vreinterpretq_u32_f32(x);
  int32x4_t exp_i = vsubq_s32(vreinterpretq_s32_u32(vshrq_n_u32(bits, 23)), vdupq_n_s32(127));
  float32x4_t m = vreinterpretq_f32_u32(
      vorrq_u32(vandq_u32(bits, vdupq_n_u32(0x007FFFFFu)), vdupq_n_u32(0x3F800000u)));
  const uint32x4_t ge_sqrt2 = vcgeq_f32(m, vdupq_n_f32(1.41421356237f));
  m = vbslq_f32(ge_sqrt2, vmulq_n_f32(m, 0.5f), m);
  exp_i = vaddq_s32(exp_i, vreinterpretq_s32_u32(vandq_u32(ge_sqrt2, vdupq_n_u32(1u))));

  const float32x4_t v_one = vdupq_n_f32(1.0f);
  const float32x4_t z = vdivq_f32(vsubq_f32(m, v_one), vaddq_f32(m, v_one));
  const float32x4_t z2 = vmulq_f32(z, z);
  float32x4_t poly = vdupq_n_f32(1.0f / 7.0f);
  poly = vfmaq_f32(vdupq_n_f32(1.0f / 5.0f), poly, z2);
  poly = vfmaq_f32(vdupq_n_f32(1.0f / 3.0f), poly, z2);
  poly = vfmaq_f32(v_one, poly, z2);
  const float32x4_t log_m = vmulq_n_f32(vmulq_f32(z, poly), 2.88539008178f);  // 2 / ln(2)
  return vaddq_f32(vcvtq_f32_s32(exp_i), log_m);
}

inline float32x4_t NeonVexptefp(float32x4_t x) noexcept {
  const float32x4_t n = vrndmq_f32(x);
  const float32x4_t f = vsubq_f32(x, n);
  const float32x4_t n_clamped =
      vmaxq_f32(vminq_f32(n, vdupq_n_f32(127.0f)), vdupq_n_f32(-126.0f));
  float32x4_t p = vdupq_n_f32(1.8775767e-3f);
  p = vfmaq_f32(vdupq_n_f32(8.9893397e-3f), p, f);
  p = vfmaq_f32(vdupq_n_f32(5.5826318e-2f), p, f);
  p = vfmaq_f32(vdupq_n_f32(2.4015361e-1f), p, f);
  p = vfmaq_f32(vdupq_n_f32(6.9315308e-1f), p, f);
  p = vfmaq_f32(vdupq_n_f32(1.0f), p, f);
  const int32x4_t exp_bits =
      vshlq_n_s32(vaddq_s32(vcvtq_s32_f32(n_clamped), vdupq_n_s32(127)), 23);
  return vmulq_f32(p, vreinterpretq_f32_s32(exp_bits));
}

inline bool RunCompressorModeB(uint8_t* base, uint32_t state, uint8_t ch_count, uint32_t data_ptr,
                               uint8_t mask) noexcept {
  const float eps = LoadBEF32(base, static_cast<uint32_t>(-2113273856) + 5100u);
  const float min_gain = LoadBEF32(base, static_cast<uint32_t>(-2113929216) + 3400u);
  const float exp_f = LoadBEF32(base, state + 596u);
  const float scale_f = LoadBEF32(base, state + 616u);
  if (!(eps > 0.0f) || !std::isfinite(exp_f) || !std::isfinite(scale_f)) {
    return false;
  }

  const float c588 = LoadBEF32(base, state + 588u);
  const float c592 = LoadBEF32(base, state + 592u);
  const float c600 = LoadBEF32(base, state + 600u);
  const float c604 = LoadBEF32(base, state + 604u);
  const float c612 = LoadBEF32(base, state + 612u);

  const float32x4_t v_eps = vdupq_n_f32(eps);
  const float32x4_t v_min_gain = vdupq_n_f32(min_gain);
  const float32x4_t v_exp = vdupq_n_f32(exp_f);
  const float32x4_t v_scale = vdupq_n_f32(scale_f);

  for (uint8_t ch = 0; ch < ch_count; ++ch) {
    if (ch == 3u || (mask & (1u << ch)) == 0u) continue;
    uint8_t* ch_raw = REX_RAW_ADDR(data_ptr + uint32_t(ch) * 1024u);
    float env_a = LoadBEF32(base, state + 516u + uint32_t(ch) * 4u);
    float prev_t = LoadBEF32(base, state + 540u + uint32_t(ch) * 4u);
    float smooth = LoadBEF32(base, state + 564u + uint32_t(ch) * 4u);

    for (int b = 0; b < 64; ++b) {
      float x[4];
      float e[4];
      const float32x4_t xv = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(ch_raw + b * 16)));
      vst1q_f32(x, xv);
      for (int k = 0; k < 4; ++k) {
        env_a = float(float(std::fma(double(env_a), double(c604), double(std::fabs(x[k])))) * c600);
        e[k] = env_a;
      }

      const float32x4_t e_clamped = vmaxq_f32(vld1q_f32(e), v_eps);
      const float32x4_t pw = NeonVexptefp(vmulq_f32(NeonFastLog2Pos(e_clamped), v_exp));
      const float32x4_t tgt_v = vmaxq_f32(vmulq_f32(pw, v_scale), v_min_gain);
      float target[4];
      vst1q_f32(target, tgt_v);

      float out[4];
      for (int k = 0; k < 4; ++k) {
        const float c = (float(target[k] - prev_t) >= 0.0f) ? c588 : c592;
        smooth = float(std::fma(double(c), double(float(target[k] - smooth)), double(smooth)));
        out[k] = float(float(c612 / smooth) * x[k]);
        prev_t = target[k];
      }
      vst1q_u8(ch_raw + b * 16, vrev32q_u8(vreinterpretq_u8_f32(vld1q_f32(out))));
    }

    StoreBEF32(base, state + 516u + uint32_t(ch) * 4u, env_a);
    StoreBEF32(base, state + 540u + uint32_t(ch) * 4u, prev_t);
    StoreBEF32(base, state + 564u + uint32_t(ch) * 4u, smooth);
  }
  return true;
}

}  // namespace

REX_HOOK_RAW(sub_82934F00) {
  static std::atomic<int> s_comp_a_state{0};
  static std::atomic<int> s_comp_b_state{0};
  constexpr uint32_t kTimerBlock =
      static_cast<uint32_t>(-2095251456) + static_cast<uint32_t>(-14208);

  const uint32_t state = ctx.r3.u32;
  const uint32_t desc = ctx.r4.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || state == 0u || desc == 0u ||
      !IsContiguousGuest(state, 660u) || !IsContiguousGuest(desc + 12u, 12u) ||
      !IsContiguousGuest(kTimerBlock, 44u)) {
    __imp__sub_82934F00(ctx, base);
    return;
  }

  const uint8_t ch_count = LoadBE8(base, desc + 13u);
  const uint32_t data_ptr = LoadBE32(base, desc + 20u);
  if (ch_count > 8u || (ch_count != 0u && !IsContiguousGuest(data_ptr, uint32_t(ch_count) * 1024u))) {
    __imp__sub_82934F00(ctx, base);
    return;
  }

  const bool mode_limiter = (LoadBE8(base, state + 652u) != 0u);
  const uint8_t mask = LoadBE8(base, state + 658u);
  std::atomic<int>& mode_state = mode_limiter ? s_comp_a_state : s_comp_b_state;
  if (mode_state.load(std::memory_order_relaxed) < 0) {
    __imp__sub_82934F00(ctx, base);
    return;
  }

  if (g_liberty_libmain_audio_muted.load(std::memory_order_relaxed)) {
    for (uint8_t ch = 0; ch < ch_count; ++ch) {
      if ((mask & (1u << ch)) == 0u) continue;
      if (!mode_limiter && ch == 3u) continue;
      std::memset(REX_RAW_ADDR(data_ptr + uint32_t(ch) * 1024u), 0, 1024u);
    }
    FinishCompressorTimer(base);
    ctx.r3.s64 = 0;
    return;
  }

  bool any_active = false;
  for (uint8_t ch = 0; ch < ch_count; ++ch) {
    if ((mask & (1u << ch)) != 0u && (mode_limiter || ch != 3u)) {
      any_active = true;
      break;
    }
  }

  if (any_active && mode_state.load(std::memory_order_acquire) == 0) [[unlikely]] {
    uint8_t orig_state[660];
    uint8_t orig_timer[44];
    std::vector<uint8_t> orig_audio(uint32_t(ch_count) * 1024u);
    std::memcpy(orig_state, REX_RAW_ADDR(state), sizeof(orig_state));
    std::memcpy(orig_timer, REX_RAW_ADDR(kTimerBlock), sizeof(orig_timer));
    std::memcpy(orig_audio.data(), REX_RAW_ADDR(data_ptr), orig_audio.size());

    bool ok_run = true;
    if (mode_limiter) {
      RunCompressorModeA(base, state, ch_count, data_ptr, mask);
    } else {
      ok_run = RunCompressorModeB(base, state, ch_count, data_ptr, mask);
    }
    if (ok_run) {
      FinishCompressorTimer(base);
      uint8_t neon_state[660];
      std::vector<uint8_t> neon_audio(orig_audio.size());
      std::memcpy(neon_state, REX_RAW_ADDR(state), sizeof(neon_state));
      std::memcpy(neon_audio.data(), REX_RAW_ADDR(data_ptr), neon_audio.size());

      std::memcpy(REX_RAW_ADDR(state), orig_state, sizeof(orig_state));
      std::memcpy(REX_RAW_ADDR(kTimerBlock), orig_timer, sizeof(orig_timer));
      std::memcpy(REX_RAW_ADDR(data_ptr), orig_audio.data(), orig_audio.size());
      __imp__sub_82934F00(ctx, base);

      auto load_f = [](const uint8_t* p) {
        uint32_t b;
        std::memcpy(&b, p, 4);
        b = __builtin_bswap32(b);
        float f;
        std::memcpy(&f, &b, 4);
        return f;
      };
      float max_err = 0.0f;
      for (uint8_t ch = 0; ch < ch_count; ++ch) {
        if ((mask & (1u << ch)) == 0u || (!mode_limiter && ch == 3u)) continue;
        for (uint32_t s = 0; s < 256u; ++s) {
          const float nf = load_f(neon_audio.data() + uint32_t(ch) * 1024u + s * 4u);
          const float pf = LoadBEF32(base, data_ptr + uint32_t(ch) * 1024u + s * 4u);
          max_err = std::max(max_err, std::fabs(nf - pf));
        }
        const int off = (mode_limiter ? 492 : 564) + int(ch) * 4;
        max_err = std::max(max_err,
                           std::fabs(load_f(neon_state + off) - LoadBEF32(base, state + uint32_t(off))));
      }
      if (max_err < 1e-4f) {
        mode_state.store(1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, "HashCity",
                            "hot-hook: sub_82934F00 Mode %c NEON verified (max_err=%.2e)",
                            mode_limiter ? 'A' : 'B', double(max_err));
      } else {
        mode_state.store(-1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_WARN, "HashCity",
                            "hot-hook: sub_82934F00 Mode %c NEON mismatch (err=%.2e), fallback",
                            mode_limiter ? 'A' : 'B', double(max_err));
      }
      return;
    }
  }

  if (ch_count != 0u) {
    if (mode_limiter) {
      RunCompressorModeA(base, state, ch_count, data_ptr, mask);
    } else if (!RunCompressorModeB(base, state, ch_count, data_ptr, mask)) {
      __imp__sub_82934F00(ctx, base);
      return;
    }
  }
  FinishCompressorTimer(base);
  ctx.r3.s64 = 0;
}

// ===========================================================================
// Wave 3 Native ARM64 / NEON Hot Hooks
// ===========================================================================

namespace {

// ---------------------------------------------------------------------------
// Helpers for Wave 3 verified hooks
// ---------------------------------------------------------------------------
inline uint32_t RunAtStringHashNative(const char* p, uint32_t h) noexcept {
  const bool quoted = (*p == '"');
  if (quoted) ++p;
  for (;;) {
    int8_t c = static_cast<int8_t>(*p++);
    if (c == 0 || (quoted && c == '"')) break;
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<int8_t>(c + 32);
    } else if (c == '\\') {
      c = '/';
    }
    h = static_cast<uint32_t>(static_cast<int32_t>(h) + static_cast<int32_t>(c));
    h += (h << 10);
    h ^= (h >> 6);
  }
  const uint32_t h1 = h + (h << 3);
  const uint32_t h2 = h1 ^ (h1 >> 11);
  return h2 + (h2 << 15);
}

inline int64_t RunSlotTable64Native(uint8_t* base, uint32_t obj, uint16_t id, uint32_t ptr) noexcept {
  StoreBE32(base, obj + 756u, 0u);
  if (id == 0xFFFFu) {
    std::memset(REX_RAW_ADDR(obj + 244u), 0xFF, 128u);
    std::memset(REX_RAW_ADDR(obj + 372u), 0x00, 256u);
    std::memset(REX_RAW_ADDR(obj + 628u), 0x00, 128u);
    std::memset(REX_RAW_ADDR(obj + 106u), 0x00, 128u);
    return 1;
  }

  const uint8_t* ids_raw = REX_RAW_ADDR(obj + 244u);
  const uint8_t* cnt_raw = REX_RAW_ADDR(obj + 106u);
  const uint16x8_t v_id_be = vdupq_n_u16(__builtin_bswap16(id));
  const uint16x8_t v_ffff = vdupq_n_u16(0xFFFFu);
  const uint16x8_t v_zero = vdupq_n_u16(0u);

  for (uint32_t base_i = 0; base_i < 64u; base_i += 8u) {
    uint16x8_t ids_v, cnt_v;
    std::memcpy(&ids_v, ids_raw + base_i * 2u, 16);
    std::memcpy(&cnt_v, cnt_raw + base_i * 2u, 16);
    const uint16x8_t hit =
        vorrq_u16(vorrq_u16(vceqq_u16(ids_v, v_id_be), vceqq_u16(ids_v, v_ffff)),
                  vceqq_u16(cnt_v, v_zero));
    if (vmaxvq_u16(hit) == 0u) continue;
    for (uint32_t k = 0; k < 8u; ++k) {
      const uint32_t i = base_i + k;
      const uint16_t cur_id = LoadBE16(base, obj + 244u + i * 2u);
      if (cur_id == id && LoadBE32(base, obj + 372u + i * 4u) == ptr) {
        StoreBE32(base, obj + 756u, i);
        return 0;
      }
      if (cur_id == 0xFFFFu || LoadBE16(base, obj + 106u + i * 2u) == 0u) {
        StoreBE32(base, obj + 756u, i);
        StoreBE16(base, obj + 244u + i * 2u, id);
        StoreBE32(base, obj + 372u + i * 4u, ptr);
        if (i > 0u) {
          const uint16_t prev_off = LoadBE16(base, obj + 628u + (i - 1u) * 2u);
          const uint16_t prev_cnt = LoadBE16(base, obj + 106u + (i - 1u) * 2u);
          StoreBE16(base, obj + 628u + i * 2u, static_cast<uint16_t>(prev_off + prev_cnt));
        }
        return 1;
      }
    }
  }
  StoreBE32(base, obj + 756u, 0xFFFFFFFFu);
  return 0;
}

inline bool RunAnimWeightBlendNative(uint8_t* base, uint32_t prios_addr, uint32_t weights_addr,
                                     int32_t count) noexcept {
  if (count <= 0) return true;
  if (count > 288) return false;
  float sum[9] = {};
  uint32_t cnt[9] = {};
  uint16_t idx[9][32];
  float w[288];

  for (int32_t i = 0; i < count; ++i) {
    const uint32_t p = LoadBE32(base, prios_addr + uint32_t(i) * 4u);
    if (p >= 9u || cnt[p] >= 32u) return false;
    const float wi = LoadBEF32(base, weights_addr + uint32_t(i) * 4u);
    w[i] = wi;
    sum[p] = float(sum[p] + wi);
    idx[p][cnt[p]++] = static_cast<uint16_t>(i);
  }

  float remaining = LoadBEF32(base, static_cast<uint32_t>(-2113929216) + 3400u);
  const float zero_f = LoadBEF32(base, static_cast<uint32_t>(-2113929216) + 2612u);
  bool any_modified = false;
  for (int p = 8; p >= 0; --p) {
    if (remaining < sum[p]) {
      const uint32_t c = cnt[p];
      if (c == 0u) return false;
      any_modified = true;
      if (c == 1u) {
        w[idx[p][0]] = remaining;
      } else {
        for (uint32_t k = 0; k < c; ++k) {
          const uint16_t pos = idx[p][k];
          w[pos] = float(w[pos] * remaining);
        }
      }
      remaining = zero_f;
    } else {
      remaining = float(remaining - sum[p]);
    }
  }
  if (any_modified) {
    for (int32_t i = 0; i < count; ++i) {
      StoreBEF32(base, weights_addr + uint32_t(i) * 4u, w[i]);
    }
  }
  return true;
}

inline float32x4_t VoiceLoadBeF32(const uint8_t* p) noexcept {
  return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p)));
}

inline void VoiceStoreBeF32(uint8_t* p, float32x4_t v) noexcept {
  vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v)));
}

inline void RunVoiceAccumRampNeon(uint8_t* dst_raw, const uint8_t* src_raw, float old_g,
                                  float new_g, float inv256, float c4) noexcept {
#if defined(__clang__)
#pragma clang fp contract(off)
#pragma clang fp reassociate(off)
#endif
  const float step = float(float(new_g - old_g) * inv256);
  const float s2 = float(step + step);
  const float s3 = float(s2 + step);
  const float step4 = float(step * c4);
  alignas(16) const float init_lanes[4] = {old_g, float(old_g + step), float(old_g + s2),
                                           float(old_g + s3)};
  float32x4_t g = vld1q_f32(init_lanes);
  const float32x4_t dg = vdupq_n_f32(step4);

  for (uint32_t off = 0; off < 1024u; off += 16u) {
    const float32x4_t s = VoiceLoadBeF32(src_raw + off);
    const float32x4_t d = VoiceLoadBeF32(dst_raw + off);
    const float32x4_t out = vaddq_f32(vmulq_f32(s, g), d);
    g = vaddq_f32(g, dg);
    VoiceStoreBeF32(dst_raw + off, out);
  }
}

inline void RunVoiceOverwriteRampNeon(uint8_t* dst_raw, const uint8_t* src_raw, float old_g,
                                      float new_g, float inv256, float c4) noexcept {
#if defined(__clang__)
#pragma clang fp contract(off)
#pragma clang fp reassociate(off)
#endif
  const float step = float(float(new_g - old_g) * inv256);
  const float s2 = float(step + step);
  const float s3 = float(s2 + step);
  const float step4 = float(step * c4);
  alignas(16) const float init_lanes[4] = {old_g, float(old_g + step), float(old_g + s2),
                                           float(old_g + s3)};
  float32x4_t g = vld1q_f32(init_lanes);
  const float32x4_t dg = vdupq_n_f32(step4);

  for (uint32_t off = 0; off < 1024u; off += 16u) {
    const float32x4_t s = VoiceLoadBeF32(src_raw + off);
    const float32x4_t out = vmulq_f32(s, g);
    g = vaddq_f32(g, dg);
    VoiceStoreBeF32(dst_raw + off, out);
  }
}

inline void RunVoiceAddUnityNeon(uint8_t* dst_raw, const uint8_t* src_raw) noexcept {
#if defined(__clang__)
#pragma clang fp contract(off)
#pragma clang fp reassociate(off)
#endif
  for (uint32_t off = 0; off < 1024u; off += 16u) {
    const float32x4_t s = VoiceLoadBeF32(src_raw + off);
    const float32x4_t d = VoiceLoadBeF32(dst_raw + off);
    VoiceStoreBeF32(dst_raw + off, vaddq_f32(d, s));
  }
}

inline void CopyMatchBytes(uint8_t* dst, const uint8_t* src, uint32_t len, uint32_t dist,
                           bool from_out) noexcept {
  if (!from_out || dist >= len) {
    std::memcpy(dst, src, len);
    return;
  }
  if (dist == 1u) {
    std::memset(dst, src[0], len);
    return;
  }
  while (len > 0u) {
    const uint32_t chunk = std::min(dist, len);
    std::memcpy(dst, src, chunk);
    dst += chunk;
    dist += chunk;
    len -= chunk;
  }
}

inline void RunInflateFastNative(uint8_t* base, uint32_t strm_addr, uint32_t start) noexcept {
  const uint32_t state_addr = LoadBE32(base, strm_addr + 28u);
  const uint32_t next_in_addr = LoadBE32(base, strm_addr + 0u);
  const uint32_t avail_in = LoadBE32(base, strm_addr + 4u);
  const uint32_t next_out_addr = LoadBE32(base, strm_addr + 12u);
  const uint32_t avail_out = LoadBE32(base, strm_addr + 16u);

  const uint32_t wsize = LoadBE32(base, state_addr + 40u);
  const uint32_t whave = LoadBE32(base, state_addr + 44u);
  const uint32_t write = LoadBE32(base, state_addr + 48u);
  const uint32_t window_addr = LoadBE32(base, state_addr + 52u);
  uint32_t hold = LoadBE32(base, state_addr + 56u);
  uint32_t bits = LoadBE32(base, state_addr + 60u);
  const uint32_t lcode_addr = LoadBE32(base, state_addr + 76u);
  const uint32_t dcode_addr = LoadBE32(base, state_addr + 80u);
  const uint32_t lbits = LoadBE32(base, state_addr + 84u);
  const uint32_t dbits = LoadBE32(base, state_addr + 88u);

  const uint32_t lmask = (1u << lbits) - 1u;
  const uint32_t dmask = (1u << dbits) - 1u;

  const uint8_t* in = REX_RAW_ADDR(next_in_addr) - 1;
  const uint8_t* const last = in + (avail_in - 5u);
  uint8_t* out = REX_RAW_ADDR(next_out_addr) - 1;
  const uint8_t* const beg = out - (start - avail_out);
  const uint8_t* const end = out + (avail_out - 257u);
  const uint8_t* const window = wsize ? REX_RAW_ADDR(window_addr) : nullptr;
  const uint8_t* const lcode = REX_RAW_ADDR(lcode_addr);
  const uint8_t* const dcode = REX_RAW_ADDR(dcode_addr);

  constexpr uint32_t kErrBase = static_cast<uint32_t>(-2113339392);
  uint8_t op, b;
  uint16_t val;

  auto load_code = [](const uint8_t* tbl, uint32_t idx, uint8_t& out_op, uint8_t& out_b,
                      uint16_t& out_val) noexcept {
    uint32_t raw;
    std::memcpy(&raw, tbl + size_t(idx) * 4u, sizeof(raw));
    out_val = __builtin_bswap16(static_cast<uint16_t>(raw));
    out_op = static_cast<uint8_t>(raw >> 16);
    out_b = static_cast<uint8_t>(raw >> 24);
  };

  do {
    if (bits < 15u) {
      hold += uint32_t(*++in) << bits;
      bits += 8u;
      hold += uint32_t(*++in) << bits;
      bits += 8u;
    }
    load_code(lcode, hold & lmask, op, b, val);
  dolen:
    bits -= b;
    hold >>= b;
    if (op == 0u) {
      *++out = static_cast<uint8_t>(val);
    } else if (op & 16u) {
      uint32_t len = val;
      const uint32_t extra = op & 15u;
      if (extra) {
        if (bits < extra) {
          hold += uint32_t(*++in) << bits;
          bits += 8u;
        }
        len += hold & ((1u << extra) - 1u);
        bits -= extra;
        hold >>= extra;
      }
      if (bits < 15u) {
        hold += uint32_t(*++in) << bits;
        bits += 8u;
        hold += uint32_t(*++in) << bits;
        bits += 8u;
      }
      load_code(dcode, hold & dmask, op, b, val);
    dodist:
      bits -= b;
      hold >>= b;
      if (op & 16u) {
        uint32_t dist = val;
        const uint32_t dextra = op & 15u;
        if (bits < dextra) {
          hold += uint32_t(*++in) << bits;
          bits += 8u;
          if (bits < dextra) {
            hold += uint32_t(*++in) << bits;
            bits += 8u;
          }
        }
        dist += hold & ((1u << dextra) - 1u);
        bits -= dextra;
        hold >>= dextra;
        const uint32_t have = static_cast<uint32_t>(out - beg);
        if (dist > have) {
          uint32_t win_off = dist - have;
          if (win_off > whave) {
            StoreBE32(base, strm_addr + 24u, kErrBase + static_cast<uint32_t>(-23108));
            StoreBE32(base, state_addr + 0u, 27u);
            break;
          }
          const uint8_t* from = window - 1;
          if (write == 0u) {
            from += wsize - win_off;
            if (win_off < len) {
              CopyMatchBytes(out + 1, from + 1, win_off, win_off, false);
              out += win_off;
              len -= win_off;
              CopyMatchBytes(out + 1, (out - dist) + 1, len, dist, true);
              out += len;
            } else {
              CopyMatchBytes(out + 1, from + 1, len, len, false);
              out += len;
            }
          } else if (write < win_off) {
            from += wsize + write - win_off;
            win_off -= write;
            if (win_off < len) {
              CopyMatchBytes(out + 1, from + 1, win_off, win_off, false);
              out += win_off;
              len -= win_off;
              from = window - 1;
              if (write < len) {
                CopyMatchBytes(out + 1, from + 1, write, write, false);
                out += write;
                len -= write;
                CopyMatchBytes(out + 1, (out - dist) + 1, len, dist, true);
                out += len;
              } else {
                CopyMatchBytes(out + 1, from + 1, len, len, false);
                out += len;
              }
            } else {
              CopyMatchBytes(out + 1, from + 1, len, len, false);
              out += len;
            }
          } else {
            from += write - win_off;
            if (win_off < len) {
              CopyMatchBytes(out + 1, from + 1, win_off, win_off, false);
              out += win_off;
              len -= win_off;
              CopyMatchBytes(out + 1, (out - dist) + 1, len, dist, true);
              out += len;
            } else {
              CopyMatchBytes(out + 1, from + 1, len, len, false);
              out += len;
            }
          }
        } else {
          CopyMatchBytes(out + 1, (out - dist) + 1, len, dist, true);
          out += len;
        }
      } else if ((op & 64u) == 0u) {
        load_code(dcode, val + (hold & ((1u << op) - 1u)), op, b, val);
        goto dodist;
      } else {
        StoreBE32(base, strm_addr + 24u, kErrBase + static_cast<uint32_t>(-23132));
        StoreBE32(base, state_addr + 0u, 27u);
        break;
      }
    } else if ((op & 64u) == 0u) {
      load_code(lcode, val + (hold & ((1u << op) - 1u)), op, b, val);
      goto dolen;
    } else if (op & 32u) {
      StoreBE32(base, state_addr + 0u, 11u);
      break;
    } else {
      StoreBE32(base, strm_addr + 24u, kErrBase + static_cast<uint32_t>(-23160));
      StoreBE32(base, state_addr + 0u, 27u);
      break;
    }
  } while (in < last && out < end);

  const uint32_t back = bits >> 3;
  in -= back;
  bits -= back << 3;
  hold &= (bits < 32u) ? ((1u << bits) - 1u) : 0xFFFFFFFFu;

  const uint32_t out_guest = next_out_addr + static_cast<uint32_t>(out + 1 - REX_RAW_ADDR(next_out_addr));
  const uint32_t in_guest = next_in_addr + static_cast<uint32_t>(in + 1 - REX_RAW_ADDR(next_in_addr));
  const uint32_t new_avail_in = 5u + static_cast<uint32_t>(last - in);
  const uint32_t new_avail_out = 257u + static_cast<uint32_t>(end - out);

  StoreBE32(base, strm_addr + 0u, in_guest);
  StoreBE32(base, strm_addr + 4u, new_avail_in);
  StoreBE32(base, strm_addr + 12u, out_guest);
  StoreBE32(base, strm_addr + 16u, new_avail_out);
  StoreBE32(base, state_addr + 56u, hold);
  StoreBE32(base, state_addr + 60u, bits);
}

inline float RunGetStringWidthNative(PPCContext& ctx, uint8_t* base, uint32_t str_addr,
                                     bool count_space_nl, const char* raw_str, size_t len) noexcept {
  constexpr uint32_t kZeroAddr = static_cast<uint32_t>(-2113929216) + 2612u;
  constexpr uint32_t kFontSlotGlobal = static_cast<uint32_t>(-2102853632) + 13732u;
  constexpr uint32_t kDivisorAddr = static_cast<uint32_t>(-2102853632) + 17576u;
  constexpr uint32_t kFontStateBase = static_cast<uint32_t>(-2101739520) + static_cast<uint32_t>(-24296);
  constexpr uint32_t kGlyphBase = static_cast<uint32_t>(-2101739520) + static_cast<uint32_t>(-26176);
  constexpr uint32_t kCharMapBase = static_cast<uint32_t>(-2101739520) + static_cast<uint32_t>(-28480);
  constexpr uint32_t kBtnWidthBase = static_cast<uint32_t>(-2101739520) + static_cast<uint32_t>(-24672);
  constexpr uint32_t kCustomIconWAddr = static_cast<uint32_t>(-2101739520) + static_cast<uint32_t>(-24676);

  const int32_t slot_g = int32_t(LoadBE32(base, kFontSlotGlobal));
  const uint32_t slot =
      slot_g != -1 ? uint32_t(slot_g)
                   : ((LoadBE32(base, LoadBE32(base, ctx.r13.u32) + 8u) >> 2) & 1u);

  const uint32_t fs_addr = kFontStateBase + slot * 68u;
  const uint8_t flag22 = LoadBE8(base, fs_addr + 22u);
  const uint8_t flag24 = LoadBE8(base, fs_addr + 24u);
  const uint8_t font_id = LoadBE8(base, fs_addr + 40u);
  const uint8_t sub_id = LoadBE8(base, fs_addr + 41u);
  const float scale_x = LoadBEF32(base, fs_addr + 4u);
  const float kern = LoadBEF32(base, fs_addr + 52u);
  const float divisor = LoadBEF32(base, kDivisorAddr);
  const float f0_tbl =
      LoadBEF32(base, kGlyphBase + 424u + (uint32_t(font_id) * 125u + uint32_t(sub_id)) * 4u);

  const float fixed_w =
      flag22 == 0u
          ? float(float(float(LoadBEF32(base, kGlyphBase + uint32_t(font_id) * 500u + 420u) +
                              f0_tbl) /
                        divisor +
                        kern) *
                  scale_x)
          : 0.0f;

  const uint8_t* const glyph_row = REX_RAW_ADDR(kGlyphBase + uint32_t(font_id) * 500u);
  const uint8_t* const charmap_row =
      REX_RAW_ADDR(kCharMapBase + ((uint32_t(font_id) * 3u + uint32_t(sub_id)) << 8));

  auto char_width = [&](uint8_t ch_byte) noexcept -> float {
    if (flag22 == 0u) return fixed_w;
    const uint8_t code = static_cast<uint8_t>(ch_byte + 224u);
    const uint32_t glyph_idx = (flag24 == 0u && code == 63u) ? 208u : charmap_row[code];
    const float gw = float(double(int64_t(glyph_row[glyph_idx])));
    return float(float(float(gw + f0_tbl) / divisor + kern) * scale_x);
  };

  const float zero_f = LoadBEF32(base, kZeroAddr);
  float cur_w = zero_f;
  float max_w = zero_f;

  const char* const tilde = static_cast<const char*>(std::memchr(raw_str, '~', len));
  if (!tilde) {
    const size_t n = std::min<size_t>(len, 2047u);
    for (size_t i = 0; i < n; ++i) {
      const uint8_t c = static_cast<uint8_t>(raw_str[i]);
      if (c == 0u || (c == ' ' && !count_space_nl)) break;
      cur_w = float(char_width(c) + cur_w);
    }
    return cur_w > max_w ? cur_w : max_w;
  }

  // Fallback with guest stack copy only when string contains '~' formatting tags.
  const size_t copy_len = std::min<size_t>(len, 2047u);
  const uint32_t sp_orig = ctx.r1.u32;
  const uint32_t sp = sp_orig - 2224u;
  StoreBE32(base, sp, sp_orig);
  ctx.r1.u32 = sp;
  uint8_t* const buf = REX_RAW_ADDR(sp + 80u);
  std::memcpy(buf, REX_RAW_ADDR(str_addr), copy_len);
  buf[copy_len] = 0u;

  bool seen_nl = false;
  bool seen_content = false;
  const float tag_scale = LoadBEF32(base, fs_addr + 12u);
  const float custom_icon_w = LoadBEF32(base, kCustomIconWAddr);
  size_t idx = 0;
  for (;;) {
    const uint8_t c = buf[idx];
    if (c == 0u || (c == ' ' && !count_space_nl)) break;
    if (c == '~') {
      if (!count_space_nl && (seen_nl || seen_content)) break;
      ++idx;
      ctx.r3.u64 = (sp + 80u) + uint32_t(idx);
      sub_821F2360(ctx, base);
      const int32_t tok = int32_t(ctx.r3.s32);
      if (tok >= 256 && tok <= 296) {
        seen_content = true;
        const float bw = LoadBEF32(base, kBtnWidthBase + uint32_t(tok - 255) * 4u);
        cur_w = float(std::fma(double(bw), double(tag_scale), double(cur_w)));
      }
      if (tok >= 1000) {
        seen_content = true;
        cur_w = float(std::fma(double(tag_scale), double(custom_icon_w), double(cur_w)));
      }
      while (idx < copy_len && buf[idx] != '~') {
        if (buf[idx] == 'n') {
          if (cur_w > max_w) max_w = cur_w;
          cur_w = zero_f;
        }
        ++idx;
      }
      if (idx < copy_len) ++idx;
      if (seen_content || (idx < copy_len && buf[idx] == '~')) seen_nl = true;
    } else {
      cur_w = float(char_width(c) + cur_w);
      ++idx;
      seen_content = true;
    }
  }
  ctx.r1.u32 = sp_orig;
  return cur_w > max_w ? cur_w : max_w;
}

}  // namespace

// ---------------------------------------------------------------------------
// 11. atStringHash (sub_8284E060, 9.1M hits, 58 caller files)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_8284E060) {
  static std::atomic<int> s_test_state{0};
  const uint32_t str_addr = ctx.r3.u32;
  const uint32_t seed = ctx.r4.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || str_addr == 0u ||
      !IsContiguousGuest(str_addr, 256u) || s_test_state.load(std::memory_order_relaxed) < 0) {
    __imp__sub_8284E060(ctx, base);
    return;
  }
  const char* p = reinterpret_cast<const char*>(REX_RAW_ADDR(str_addr));
  // Ensure null terminator is safely within contiguous guest space for longer strings.
  if (!std::memchr(p, 0, 256u)) {
    const char* end4k = reinterpret_cast<const char*>(
        IsContiguousGuest(str_addr, 4096u) ? std::memchr(p, 0, 4096u) : nullptr);
    if (!end4k) {
      __imp__sub_8284E060(ctx, base);
      return;
    }
  }

  const uint32_t res = RunAtStringHashNative(p, seed);
  if (s_test_state.load(std::memory_order_acquire) == 0) [[unlikely]] {
    int expected = 0;
    if (s_test_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
      __imp__sub_8284E060(ctx, base);
      if (ctx.r3.u32 == res) {
        s_test_state.store(2, std::memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, "HashCity",
                            "hot-hook: sub_8284E060 atStringHash verified");
      } else {
        s_test_state.store(-1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_WARN, "HashCity",
                            "hot-hook: sub_8284E060 mismatch (%08x vs %08x), fallback",
                            res, ctx.r3.u32);
      }
      return;
    }
  }
  ctx.r3.u64 = res;
}

// ---------------------------------------------------------------------------
// 12. 64-entry slot lookup / insert / reset (sub_8233CBF0, 12.2M hits)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_8233CBF0) {
  static std::atomic<int> s_test_state{0};
  const uint32_t obj = ctx.r3.u32;
  const uint16_t id = static_cast<uint16_t>(ctx.r4.u32 & 0xFFFFu);
  const uint32_t ptr = ctx.r5.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || obj == 0u || !IsContiguousGuest(obj, 760u) ||
      s_test_state.load(std::memory_order_relaxed) < 0) {
    __imp__sub_8233CBF0(ctx, base);
    return;
  }

  if (id != 0xFFFFu && s_test_state.load(std::memory_order_acquire) == 0) [[unlikely]] {
    int expected = 0;
    if (s_test_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
      uint8_t orig_obj[760], nat_obj[760];
      std::memcpy(orig_obj, REX_RAW_ADDR(obj), sizeof(orig_obj));
      const int64_t nat_r3 = RunSlotTable64Native(base, obj, id, ptr);
      std::memcpy(nat_obj, REX_RAW_ADDR(obj), sizeof(nat_obj));
      std::memcpy(REX_RAW_ADDR(obj), orig_obj, sizeof(orig_obj));
      __imp__sub_8233CBF0(ctx, base);
      if (ctx.r3.s64 == nat_r3 && std::memcmp(REX_RAW_ADDR(obj), nat_obj, sizeof(nat_obj)) == 0) {
        s_test_state.store(2, std::memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, "HashCity",
                            "hot-hook: sub_8233CBF0 NEON slot table verified");
      } else {
        s_test_state.store(-1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_WARN, "HashCity",
                            "hot-hook: sub_8233CBF0 mismatch (r3 %lld vs %lld), fallback",
                            static_cast<long long>(nat_r3), static_cast<long long>(ctx.r3.s64));
      }
      return;
    }
    __imp__sub_8233CBF0(ctx, base);
    return;
  }
  if (s_test_state.load(std::memory_order_acquire) == 1) [[unlikely]] {
    __imp__sub_8233CBF0(ctx, base);
    return;
  }

  ctx.r3.s64 = RunSlotTable64Native(base, obj, id, ptr);
}

// ---------------------------------------------------------------------------
// 13. 9-bucket animation weight blender (sub_82443D40, 27.1M hits)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_82443D40) {
  static std::atomic<int> s_test_state{0};
  const uint32_t obj = ctx.r3.u32;
  const int32_t count = ctx.r6.s32;
  const uint32_t weights_addr = ctx.r7.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || s_test_state.load(std::memory_order_relaxed) < 0) {
    __imp__sub_82443D40(ctx, base);
    return;
  }
  const uint32_t type = ctx.r4.u32 & 0xFFu;
  if (type >= 2u && type != 21u) return;

  if (obj == 0u || !IsContiguousGuest(obj + 8u, 4u) || count < 0 || count > 288) {
    __imp__sub_82443D40(ctx, base);
    return;
  }
  const uint32_t prios_addr = LoadBE32(base, obj + 8u);
  const uint32_t bytes = uint32_t(count) * 4u;
  if (count > 0 && (!IsContiguousGuest(prios_addr, bytes) || !IsContiguousGuest(weights_addr, bytes))) {
    __imp__sub_82443D40(ctx, base);
    return;
  }

  if (count > 0 && s_test_state.load(std::memory_order_acquire) == 0) [[unlikely]] {
    int expected = 0;
    if (s_test_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
      uint8_t orig_w[288 * 4], nat_w[288 * 4];
      std::memcpy(orig_w, REX_RAW_ADDR(weights_addr), bytes);
      if (RunAnimWeightBlendNative(base, prios_addr, weights_addr, count)) {
        std::memcpy(nat_w, REX_RAW_ADDR(weights_addr), bytes);
        std::memcpy(REX_RAW_ADDR(weights_addr), orig_w, bytes);
        __imp__sub_82443D40(ctx, base);
        float max_err = 0.0f;
        for (int32_t i = 0; i < count; ++i) {
          uint32_t nb;
          std::memcpy(&nb, nat_w + uint32_t(i) * 4u, 4);
          nb = __builtin_bswap32(nb);
          float nf;
          std::memcpy(&nf, &nb, 4);
          max_err = std::max(max_err, std::fabs(nf - LoadBEF32(base, weights_addr + uint32_t(i) * 4u)));
        }
        if (max_err <= 1e-6f) {
          s_test_state.store(2, std::memory_order_release);
          __android_log_print(ANDROID_LOG_INFO, "HashCity",
                              "hot-hook: sub_82443D40 anim weight blender verified (max_err=%.2e)",
                              double(max_err));
        } else {
          s_test_state.store(-1, std::memory_order_release);
          __android_log_print(ANDROID_LOG_WARN, "HashCity",
                              "hot-hook: sub_82443D40 mismatch (err=%.2e), fallback",
                              double(max_err));
        }
        return;
      } else {
        std::memcpy(REX_RAW_ADDR(weights_addr), orig_w, bytes);
        s_test_state.store(0, std::memory_order_release);
        __imp__sub_82443D40(ctx, base);
        return;
      }
    }
    __imp__sub_82443D40(ctx, base);
    return;
  }
  if (s_test_state.load(std::memory_order_acquire) == 1) [[unlikely]] {
    __imp__sub_82443D40(ctx, base);
    return;
  }

  if (!RunAnimWeightBlendNative(base, prios_addr, weights_addr, count)) {
    __imp__sub_82443D40(ctx, base);
  }
}

// ---------------------------------------------------------------------------
// 14. XAudio2 Voice Matrix Mixer + Mute-Skip (sub_821997F8, 11.7M hits)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_821997F8) {
  static std::atomic<int> s_mode0_test{0};
  static std::atomic<int> s_mode1_test{0};
  const uint32_t mixer = ctx.r3.u32;
  const uint32_t src_arg = ctx.r4.u32;
  const uint32_t dst_arg = ctx.r5.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || mixer == 0u || src_arg < 8u || dst_arg < 8u ||
      s_mode0_test.load(std::memory_order_relaxed) < 0 ||
      s_mode1_test.load(std::memory_order_relaxed) < 0) {
    __imp__sub_821997F8(ctx, base);
    return;
  }

  const uint32_t src_desc = src_arg - 8u;
  const uint32_t dst_desc = dst_arg - 8u;
  constexpr uint32_t kMixSpinLock = static_cast<uint32_t>(-2095185920) + 19896u;
  if (!IsContiguousGuest(mixer, 32u) || !IsContiguousGuest(src_desc, 32u) ||
      !IsContiguousGuest(dst_desc, 32u) || !IsContiguousGuest(kMixSpinLock, 16u)) {
    __imp__sub_821997F8(ctx, base);
    return;
  }

  const uint8_t src_ch = LoadBE8(base, src_desc + 21u);
  const uint32_t src_buf = LoadBE32(base, src_desc + 28u);
  const uint8_t dst_ch = LoadBE8(base, dst_desc + 21u);
  const uint32_t dst_buf = LoadBE32(base, dst_desc + 28u);
  const uint8_t entry_cnt = LoadBE8(base, mixer + 16u);
  const uint32_t entries_ptr = LoadBE32(base, mixer + 20u);

  if (src_ch > 16u || dst_ch > 16u ||
      (src_ch && !IsContiguousGuest(src_buf, uint32_t(src_ch) * 1024u)) ||
      (dst_ch && !IsContiguousGuest(dst_buf, uint32_t(dst_ch) * 1024u)) ||
      (entry_cnt && !IsContiguousGuest(entries_ptr, uint32_t(entry_cnt) * 12u))) {
    __imp__sub_821997F8(ctx, base);
    return;
  }

  const bool muted = g_liberty_libmain_audio_muted.load(std::memory_order_relaxed);
  const uint8_t mode26_init = LoadBE8(base, mixer + 26u);
  if (!muted && entry_cnt > 0u && dst_buf != 0u && src_buf != 0u &&
      ((mode26_init == 0u && s_mode0_test.load(std::memory_order_acquire) == 0) ||
       (mode26_init == 1u && s_mode1_test.load(std::memory_order_acquire) == 0))) [[unlikely]] {
    std::atomic<int>& flag = (mode26_init == 0u) ? s_mode0_test : s_mode1_test;
    int expected = 0;
    if (flag.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
      const float inv256 = LoadBEF32(base, static_cast<uint32_t>(-2113142784) + static_cast<uint32_t>(-4424));
      const float c4 = LoadBEF32(base, static_cast<uint32_t>(-2113142784) + static_cast<uint32_t>(-31756));
      std::vector<uint8_t> orig_dst(uint32_t(dst_ch) * 1024u);
      std::vector<uint8_t> orig_entries(uint32_t(entry_cnt) * 12u);
      std::memcpy(orig_dst.data(), REX_RAW_ADDR(dst_buf), orig_dst.size());
      std::memcpy(orig_entries.data(), REX_RAW_ADDR(entries_ptr), orig_entries.size());

      if (mode26_init == 0u) {
        // Test full Mode 0 directly against __imp__sub_821997F8 when lock is unowned.
        if (LoadBE32(base, kMixSpinLock + 4u) == 0u) {
          __imp__sub_821997F8(ctx, base);
          std::vector<uint8_t> gold_dst(orig_dst.size());
          std::memcpy(gold_dst.data(), REX_RAW_ADDR(dst_buf), gold_dst.size());
          std::memcpy(REX_RAW_ADDR(dst_buf), orig_dst.data(), orig_dst.size());
          std::memcpy(REX_RAW_ADDR(entries_ptr), orig_entries.data(), orig_entries.size());

          for (uint8_t i = 0; i < entry_cnt; ++i) {
            const uint32_t e = entries_ptr + uint32_t(i) * 12u;
            const uint8_t in_c = LoadBE8(base, e + 0u);
            const uint8_t out_c = LoadBE8(base, e + 1u);
            const float new_g = LoadBEF32(base, e + 8u);
            if (out_c < dst_ch && in_c < src_ch) {
              const float old_g = LoadBEF32(base, e + 4u);
              RunVoiceAccumRampNeon(REX_RAW_ADDR(dst_buf + uint32_t(out_c) * 1024u),
                                    REX_RAW_ADDR(src_buf + uint32_t(in_c) * 1024u), old_g, new_g,
                                    inv256, c4);
              StoreBEF32(base, e + 4u, new_g);
            }
          }
          float max_err = 0.0f;
          for (uint32_t k = 0; k < uint32_t(dst_ch) * 256u; ++k) {
            uint32_t gb;
            std::memcpy(&gb, gold_dst.data() + k * 4u, 4);
            gb = __builtin_bswap32(gb);
            float gf;
            std::memcpy(&gf, &gb, 4);
            max_err = std::max(max_err, std::fabs(gf - LoadBEF32(base, dst_buf + k * 4u)));
          }
          if (max_err <= 1e-5f) {
            flag.store(2, std::memory_order_release);
            __android_log_print(ANDROID_LOG_INFO, "HashCity",
                                "hot-hook: sub_821997F8 Mode 0 NEON verified (max_err=%.2e)",
                                double(max_err));
          } else {
            flag.store(-1, std::memory_order_release);
            __android_log_print(ANDROID_LOG_WARN, "HashCity",
                                "hot-hook: sub_821997F8 Mode 0 mismatch (err=%.2e), fallback",
                                double(max_err));
            std::memcpy(REX_RAW_ADDR(dst_buf), gold_dst.data(), gold_dst.size());
          }
          ctx.r3.s64 = 0;
          return;
        }
        flag.store(0, std::memory_order_release);
      } else {
        // Self-test NEON overwrite ramp kernel against scalar formula.
        alignas(16) uint8_t test_dst[1024], test_src[1024];
        for (int s = 0; s < 256; ++s) {
          uint32_t be;
          float fv = float((s - 128) * 0.005f);
          std::memcpy(&be, &fv, 4);
          be = __builtin_bswap32(be);
          std::memcpy(test_src + s * 4, &be, 4);
        }
        RunVoiceOverwriteRampNeon(test_dst, test_src, 0.25f, 0.90f, inv256, c4);
        const float st = float(float(0.90f - 0.25f) * inv256);
        const float st4 = float(st * c4);
        float max_err = 0.0f;
        for (int s = 0; s < 256; ++s) {
          const int grp = s >> 2;
          const int lane = s & 3;
          const float g_ref = (0.25f + st * float(lane)) + st4 * float(grp);
          uint32_t sb, db;
          std::memcpy(&sb, test_src + s * 4, 4);
          sb = __builtin_bswap32(sb);
          std::memcpy(&db, test_dst + s * 4, 4);
          db = __builtin_bswap32(db);
          float sf, df;
          std::memcpy(&sf, &sb, 4);
          std::memcpy(&df, &db, 4);
          max_err = std::max(max_err, std::fabs(df - (sf * g_ref)));
        }
        if (max_err <= 1e-6f) {
          flag.store(2, std::memory_order_release);
          __android_log_print(ANDROID_LOG_INFO, "HashCity",
                              "hot-hook: sub_821997F8 Mode 1 NEON verified (max_err=%.2e)",
                              double(max_err));
        } else {
          flag.store(-1, std::memory_order_release);
          __android_log_print(ANDROID_LOG_WARN, "HashCity",
                              "hot-hook: sub_821997F8 Mode 1 mismatch (err=%.2e), fallback",
                              double(max_err));
          __imp__sub_821997F8(ctx, base);
          return;
        }
      }
    }
  }

  uint8_t active_dst_ch = dst_ch;
  if (mode26_init == 1u) {
    active_dst_ch = LoadBE8(base, mixer + 25u);
    const uint32_t sp_orig = ctx.r1.u32;
    const uint32_t sp = sp_orig - 272u;
    StoreBE32(base, sp, sp_orig);
    ctx.r1.u32 = sp;
    StoreBE64(base, sp + 96u, LoadBE64(base, dst_desc + 20u));
    StoreBE32(base, sp + 104u, dst_buf);
    *REX_RAW_ADDR(sp + 97u) = active_dst_ch;
    ctx.r3.u64 = dst_desc;
    ctx.r4.u64 = sp + 96u;
    ctx.r5.s64 = 1;
    __imp__sub_8218FD70(ctx, base);
    ctx.r1.u32 = sp_orig;
    if (ctx.r3.s32 < 0) {
      return;
    }
  } else {
    active_dst_ch = LoadBE8(base, dst_desc + 21u);
  }
  const uint8_t dst_ch_loop = active_dst_ch;
  if (dst_ch_loop > 16u || (dst_ch_loop && !IsContiguousGuest(dst_buf, uint32_t(dst_ch_loop) * 1024u))) {
    __imp__sub_821997F8(ctx, base);
    return;
  }

  __imp__KeRaiseIrqlToDpcLevel(ctx, base);
  const uint8_t saved_irql = static_cast<uint8_t>(ctx.r3.u32);
  const uint32_t r13_val = ctx.r13.u32;
  uint32_t lock_cnt = LoadBE32(base, kMixSpinLock + 4u);
  if (lock_cnt == 0u || LoadBE32(base, kMixSpinLock + 8u) != r13_val) {
    ctx.r3.u64 = kMixSpinLock;
    __imp__KeAcquireSpinLockAtRaisedIrql(ctx, base);
    StoreBE32(base, kMixSpinLock + 8u, r13_val);
    *REX_RAW_ADDR(kMixSpinLock + 12u) = saved_irql;
    lock_cnt = LoadBE32(base, kMixSpinLock + 4u);
  }
  StoreBE32(base, kMixSpinLock + 4u, lock_cnt + 1u);

  const float inv256 =
      LoadBEF32(base, static_cast<uint32_t>(-2113142784) + static_cast<uint32_t>(-4424));
  const float c4 =
      LoadBEF32(base, static_cast<uint32_t>(-2113142784) + static_cast<uint32_t>(-31756));

  if (entry_cnt != 0u) {
    const uint8_t out_limit = dst_ch_loop;
    for (uint8_t i = 0; i < entry_cnt; ++i) {
      const uint32_t e = entries_ptr + uint32_t(i) * 12u;
      const uint8_t in_c = LoadBE8(base, e + 0u);
      const uint8_t out_c = LoadBE8(base, e + 1u);
      const float new_g = LoadBEF32(base, e + 8u);
      if (out_c >= out_limit) continue;
      if (in_c >= src_ch) {
        if (LoadBE8(base, mixer + 26u) != 0u) {
          std::memset(REX_RAW_ADDR(dst_buf + uint32_t(out_c) * 1024u), 0, 1024u);
        }
        continue;
      }
      const float old_g = LoadBEF32(base, e + 4u);
      const uint8_t mode_now = LoadBE8(base, mixer + 26u);
      if (!muted) {
        uint8_t* const dptr = REX_RAW_ADDR(dst_buf + uint32_t(out_c) * 1024u);
        const uint8_t* const sptr = REX_RAW_ADDR(src_buf + uint32_t(in_c) * 1024u);
        if (mode_now == 0u) {
          RunVoiceAccumRampNeon(dptr, sptr, old_g, new_g, inv256, c4);
        } else {
          RunVoiceOverwriteRampNeon(dptr, sptr, old_g, new_g, inv256, c4);
        }
      } else if (mode_now != 0u) {
        std::memset(REX_RAW_ADDR(dst_buf + uint32_t(out_c) * 1024u), 0, 1024u);
      }
      StoreBEF32(base, e + 4u, new_g);
    }
  } else if (src_arg != dst_arg && dst_ch_loop != 0u) {
    for (uint32_t ch = 0; ch < dst_ch_loop; ++ch) {
      const uint8_t mode_now = LoadBE8(base, mixer + 26u);
      uint8_t* const dptr = REX_RAW_ADDR(dst_buf + ch * 1024u);
      if (ch < src_ch) {
        if (mode_now != 0u) {
          if (muted) {
            std::memset(dptr, 0, 1024u);
          } else {
            std::memmove(dptr, REX_RAW_ADDR(src_buf + ch * 1024u), 1024u);
          }
        } else if (!muted) {
          RunVoiceAddUnityNeon(dptr, REX_RAW_ADDR(src_buf + ch * 1024u));
        }
      } else if (mode_now != 0u) {
        std::memset(dptr, 0, 1024u);
      }
    }
  }

  const uint32_t cur_cnt = LoadBE32(base, kMixSpinLock + 4u);
  if (cur_cnt != 0u && LoadBE32(base, kMixSpinLock + 8u) == r13_val) {
    const uint32_t next_cnt = cur_cnt - 1u;
    StoreBE32(base, kMixSpinLock + 4u, next_cnt);
    if (next_cnt == 0u) {
      const uint8_t prev_irql = LoadBE8(base, kMixSpinLock + 12u);
      *REX_RAW_ADDR(kMixSpinLock + 12u) = 0u;
      StoreBE32(base, kMixSpinLock + 8u, 0u);
      ctx.r3.u64 = kMixSpinLock;
      __imp__KeReleaseSpinLockFromRaisedIrql(ctx, base);
      ctx.r3.u64 = prev_irql;
      __imp__KfLowerIrql(ctx, base);
    }
  }
  ctx.r3.s64 = 0;
}

// ---------------------------------------------------------------------------
// 15. zlib inflate_fast (sub_828774D8, 7.9M hits)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_828774D8) {
  static std::atomic<int> s_test_state{0};
  const uint32_t strm_addr = ctx.r3.u32;
  const uint32_t start = ctx.r4.u32;
  if (!REXCVAR_GET(gta4_native_hot_hooks) || strm_addr == 0u ||
      !IsContiguousGuest(strm_addr, 32u) || s_test_state.load(std::memory_order_relaxed) < 0) {
    __imp__sub_828774D8(ctx, base);
    return;
  }

  const uint32_t state_addr = LoadBE32(base, strm_addr + 28u);
  const uint32_t next_in = LoadBE32(base, strm_addr + 0u);
  const uint32_t avail_in = LoadBE32(base, strm_addr + 4u);
  const uint32_t next_out = LoadBE32(base, strm_addr + 12u);
  const uint32_t avail_out = LoadBE32(base, strm_addr + 16u);
  if (state_addr == 0u || avail_in < 6u || avail_out < 258u || start < avail_out ||
      !IsContiguousGuest(state_addr, 92u) || !IsContiguousGuest(next_in, avail_in) ||
      !IsContiguousGuest(next_out, avail_out)) {
    __imp__sub_828774D8(ctx, base);
    return;
  }

  const uint32_t back_out = start - avail_out;
  if (start == 0xFFFFFFFFu || next_out < back_out + 1u || next_in == 0u ||
      !IsContiguousGuest(next_out - back_out - 1u, start + 1u)) {
    __imp__sub_828774D8(ctx, base);
    return;
  }

  const uint32_t wsize = LoadBE32(base, state_addr + 40u);
  const uint32_t whave = LoadBE32(base, state_addr + 44u);
  const uint32_t write = LoadBE32(base, state_addr + 48u);
  const uint32_t window_addr = LoadBE32(base, state_addr + 52u);
  const uint32_t lcode_addr = LoadBE32(base, state_addr + 76u);
  const uint32_t dcode_addr = LoadBE32(base, state_addr + 80u);
  const uint32_t lbits = LoadBE32(base, state_addr + 84u);
  const uint32_t dbits = LoadBE32(base, state_addr + 88u);
  if (lbits > 15u || dbits > 15u || lcode_addr == 0u || dcode_addr == 0u ||
      whave > wsize || write > wsize ||
      (wsize != 0u && (window_addr == 0u || !IsContiguousGuest(window_addr, wsize))) ||
      !IsContiguousGuest(lcode_addr, (1u << lbits) * 4u) ||
      !IsContiguousGuest(dcode_addr, (1u << dbits) * 4u)) {
    __imp__sub_828774D8(ctx, base);
    return;
  }

  if (avail_out <= 262144u && s_test_state.load(std::memory_order_acquire) == 0) [[unlikely]] {
    int expected = 0;
    if (s_test_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
      uint8_t orig_strm[32], orig_state[92], nat_strm[32], nat_state[92];
      std::vector<uint8_t> orig_out(avail_out);
      std::memcpy(orig_strm, REX_RAW_ADDR(strm_addr), sizeof(orig_strm));
      std::memcpy(orig_state, REX_RAW_ADDR(state_addr), sizeof(orig_state));
      std::memcpy(orig_out.data(), REX_RAW_ADDR(next_out), avail_out);

      RunInflateFastNative(base, strm_addr, start);
      const uint32_t nat_written = avail_out - LoadBE32(base, strm_addr + 16u);
      std::vector<uint8_t> nat_out(nat_written);
      std::memcpy(nat_strm, REX_RAW_ADDR(strm_addr), sizeof(nat_strm));
      std::memcpy(nat_state, REX_RAW_ADDR(state_addr), sizeof(nat_state));
      if (nat_written) std::memcpy(nat_out.data(), REX_RAW_ADDR(next_out), nat_written);

      std::memcpy(REX_RAW_ADDR(strm_addr), orig_strm, sizeof(orig_strm));
      std::memcpy(REX_RAW_ADDR(state_addr), orig_state, sizeof(orig_state));
      std::memcpy(REX_RAW_ADDR(next_out), orig_out.data(), avail_out);
      __imp__sub_828774D8(ctx, base);

      const uint32_t imp_written = avail_out - LoadBE32(base, strm_addr + 16u);
      bool overlap_ok = true;
      for (uint32_t d : {2u, 3u, 5u, 7u}) {
        uint8_t pat[32]{};
        for (uint32_t i = 0; i < d; ++i) pat[i] = uint8_t(0x10u + i);
        CopyMatchBytes(pat + d, pat, 25u, d, true);
        for (uint32_t i = 0; i < 25u; ++i) {
          if (pat[d + i] != pat[i]) {
            overlap_ok = false;
            break;
          }
        }
      }
      const bool ok = overlap_ok && (nat_written == imp_written) &&
                      (std::memcmp(REX_RAW_ADDR(strm_addr), nat_strm, sizeof(nat_strm)) == 0) &&
                      (std::memcmp(REX_RAW_ADDR(state_addr), nat_state, sizeof(nat_state)) == 0) &&
                      (nat_written == 0u || std::memcmp(REX_RAW_ADDR(next_out), nat_out.data(), nat_written) == 0);
      if (ok) {
        s_test_state.store(2, std::memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, "HashCity",
                            "hot-hook: sub_828774D8 inflate_fast verified (%u bytes)", nat_written);
      } else {
        s_test_state.store(-1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_WARN, "HashCity",
                            "hot-hook: sub_828774D8 inflate_fast mismatch (w %u vs %u), fallback",
                            nat_written, imp_written);
      }
      return;
    }
    __imp__sub_828774D8(ctx, base);
    return;
  }
  if (s_test_state.load(std::memory_order_acquire) == 1) [[unlikely]] {
    __imp__sub_828774D8(ctx, base);
    return;
  }

  RunInflateFastNative(base, strm_addr, start);
}

// ---------------------------------------------------------------------------
// 16. TimeCycle / zone scalar density blender (sub_822CC090, 31.3M hits)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_822CC090) {
  static std::atomic<int> s_test_state{0};
  constexpr uint32_t kOverrideIdx = static_cast<uint32_t>(-2102788096) + static_cast<uint32_t>(-25056);
  constexpr uint32_t kZoneTableBase = static_cast<uint32_t>(-2100101120) + static_cast<uint32_t>(-17128);
  constexpr uint32_t kOneAddr = static_cast<uint32_t>(-2113929216) + 3400u;
  constexpr uint32_t kZeroAddr = static_cast<uint32_t>(-2113929216) + 2612u;

  if (!REXCVAR_GET(gta4_native_hot_hooks) || s_test_state.load(std::memory_order_relaxed) < 0) {
    __imp__sub_822CC090(ctx, base);
    return;
  }

  const int32_t ov = int32_t(LoadBE32(base, kOverrideIdx));
  if (ov != -1) {
    ctx.f1.f64 = double(LoadBEF32(base, kZoneTableBase + 72u + uint32_t(ov) * 188u));
    return;
  }

  const int32_t r29_val = ctx.r3.s32;
  const int32_t r28_val = ctx.r4.s32;
  const PPCVRegister v1_saved = ctx.v1;
  const uint64_t lr_saved = ctx.lr;

  if (ctx.r1.u32 < 1840u || !IsContiguousGuest(ctx.r1.u32 - 1840u, 1840u)) {
    __imp__sub_822CC090(ctx, base);
    return;
  }

  auto run_native = [&]() -> std::pair<bool, float> {
    const uint32_t sp_orig = ctx.r1.u32;
    const uint32_t sp = sp_orig - 1840u;
    StoreBE32(base, sp, sp_orig);
    ctx.r1.u32 = sp;

    StoreBE32(base, sp + 80u, 0u);
    ctx.r3.u64 = sp + 112u;
    ctx.r4.u64 = sp + 80u;
    ctx.r5.s64 = 0;
    ctx.v1 = v1_saved;
    __imp__sub_822CBEF8(ctx, base);
    const int32_t count = int32_t(LoadBE32(base, sp + 80u));
    if (count > 432) {
      ctx.r1.u32 = sp_orig;
      ctx.r3.s64 = r29_val;
      ctx.r4.s64 = r28_val;
      ctx.v1 = v1_saved;
      ctx.lr = lr_saved;
      return {false, 0.0f};
    }

    const float f2 = LoadBEF32(base, kOneAddr);
    float f30 = f2;
    const float f31 = LoadBEF32(base, kZeroAddr);

    if (count > 0) {
      const uint8x16_t rev = vrev64q_u8(vld1q_u8(v1_saved.u8));
      vst1q_u8(REX_RAW_ADDR(sp + 96u), vextq_u8(rev, rev, 8));

      uint64_t touched[4] = {};
      float arr[200];
      float extra[200];
      for (int32_t i = 0; i < count; ++i) {
        ctx.r3.u64 = LoadBE32(base, sp + 112u + uint32_t(i) * 4u);
        ctx.r4.u64 = sp + 96u;
        ctx.v1 = v1_saved;
        __imp__sub_822CBDB8(ctx, base);
        const float f11 = float(ctx.f1.f64);
        if (f11 > f31) {
          ctx.v1 = v1_saved;
          __imp__sub_822C97F0(ctx, base);
          const uint32_t obj = ctx.r3.u32;
          const uint32_t z = LoadBE32(base, obj + 32u);
          if (z >= 200u) {
            ctx.r1.u32 = sp_orig;
            ctx.r3.s64 = r29_val;
            ctx.r4.s64 = r28_val;
            ctx.v1 = v1_saved;
            return {false, 0.0f};
          }
          const float e_val = LoadBEF32(base, obj + 36u);
          const float prod = float(float(ctx.f1.f64) * f11);
          const uint64_t bit = 1ULL << (z & 63u);
          if ((touched[z >> 6] & bit) == 0ULL) {
            touched[z >> 6] |= bit;
            arr[z] = 0.0f;
          }
          extra[z] = e_val;
          if (float(prod - arr[z]) >= 0.0f) {
            arr[z] = prod;
          }
        }
      }

      for (uint32_t w = 0; w < 4u; ++w) {
        uint64_t m = touched[w];
        while (m != 0ULL) {
          const uint32_t z = w * 64u + static_cast<uint32_t>(std::countr_zero(m));
          m &= (m - 1ULL);
          const float f12 = arr[z];
          if (!(f12 > f31)) continue;
          float f0 = LoadBEF32(base, kZoneTableBase + 72u + z * 188u);
          const float f13 = extra[z];
          if (f13 > f31) {
            const float f10 = float(f2 - f13);
            f0 = float(std::fma(double(f13), double(f0), double(f10)));
          }
          const float inv = float(f2 - f12);
          const float scaled = float(f12 * f0);
          f30 = float(std::fma(double(inv), double(f30), double(scaled)));
        }
      }
    }

    float res = f30;
    if (r29_val > 0 && r28_val != 63) {
      ctx.r3.s64 = r29_val;
      ctx.r4.s64 = r28_val;
      ctx.v1 = v1_saved;
      __imp__sub_8251DCD8(ctx, base);
      res = float(float(ctx.f1.f64) * f30);
    }
    ctx.r1.u32 = sp_orig;
    ctx.v1 = v1_saved;
    ctx.lr = lr_saved;
    return {true, res};
  };

  const auto [ok, nat_res] = run_native();
  if (!ok) {
    __imp__sub_822CC090(ctx, base);
    return;
  }

  if (s_test_state.load(std::memory_order_acquire) == 0) [[unlikely]] {
    int expected = 0;
    if (s_test_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
      ctx.r3.s64 = r29_val;
      ctx.r4.s64 = r28_val;
      ctx.v1 = v1_saved;
      __imp__sub_822CC090(ctx, base);
      const float err = std::fabs(nat_res - float(ctx.f1.f64));
      if (err <= 1e-6f) {
        s_test_state.store(2, std::memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, "HashCity",
                            "hot-hook: sub_822CC090 zone blender verified (err=%.2e)",
                            double(err));
      } else {
        s_test_state.store(-1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_WARN, "HashCity",
                            "hot-hook: sub_822CC090 mismatch (err=%.2e), fallback", double(err));
      }
      return;
    }
  }

  ctx.f1.f64 = double(nat_res);
}

// ---------------------------------------------------------------------------
// 17. CFont::GetStringWidth (sub_821F4490, 74.9M hits)
// ---------------------------------------------------------------------------
REX_HOOK_RAW(sub_821F4490) {
  static std::atomic<int> s_test_state{0};
  const uint32_t str_addr = ctx.r3.u32;
  const bool count_space_nl = (ctx.r4.u8 != 0u);
  if (str_addr == 0u) {
    ctx.f1.f64 = double(LoadBEF32(base, static_cast<uint32_t>(-2113929216) + 2612u));
    return;
  }
  if (!REXCVAR_GET(gta4_native_hot_hooks) || !IsContiguousGuest(str_addr, 2048u) ||
      s_test_state.load(std::memory_order_relaxed) < 0) {
    __imp__sub_821F4490(ctx, base);
    return;
  }

  const char* const raw_str = reinterpret_cast<const char*>(REX_RAW_ADDR(str_addr));
  const char* const nul = static_cast<const char*>(std::memchr(raw_str, 0, 2047u));
  const size_t len = nul ? static_cast<size_t>(nul - raw_str) : 2047u;

  const uint64_t r4_saved = ctx.r4.u64;
  const float nat_w = RunGetStringWidthNative(ctx, base, str_addr, count_space_nl, raw_str, len);

  if (len > 0u && s_test_state.load(std::memory_order_acquire) == 0) [[unlikely]] {
    int expected = 0;
    if (s_test_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
      ctx.r3.u64 = str_addr;
      ctx.r4.u64 = r4_saved;
      __imp__sub_821F4490(ctx, base);
      const float err = std::fabs(nat_w - float(ctx.f1.f64));
      if (err <= 1e-5f) {
        s_test_state.store(2, std::memory_order_release);
        __android_log_print(ANDROID_LOG_INFO, "HashCity",
                            "hot-hook: sub_821F4490 CFont::GetStringWidth verified (err=%.2e)",
                            double(err));
      } else {
        s_test_state.store(-1, std::memory_order_release);
        __android_log_print(ANDROID_LOG_WARN, "HashCity",
                            "hot-hook: sub_821F4490 mismatch (%.4f vs %.4f), fallback",
                            double(nat_w), ctx.f1.f64);
      }
      return;
    }
  }

  ctx.f1.f64 = double(nat_w);
}
