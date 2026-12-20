// Power and heat: Android's performance hint (ADPF) and thermal headroom.
//
// Left alone, the CPU governor sees busy threads and raises the clocks of
// their cores toward the maximum, although a frame only has to be ready every
// 33 ms: the extra speed turns into idle time and heat. A performance hint
// session tells the system how long each frame's work took against its
// target, so it can pick the lowest clocks that still meet the target (and
// boost early when a frame runs long). The session holds the busiest threads
// of the process, re-ranked every two seconds like the thread pinning, and
// once per frame period it reports the largest CPU time any of them used.
//
// Thermal headroom (0 = cool, 1 = the device starts throttling) is read every
// two seconds and logged. With android_thermal_guard the draw distance is
// lowered before the device throttles and restored once it has cooled down,
// trading distant detail for steady clocks instead of a throttled frame rate.
// Devices without a thermal HAL report no headroom (the Retroid Pocket 5, for
// one); the guard then follows the GPU temperature instead.
//
// Both APIs are looked up at run time (performance hints need Android 13,
// thermal headroom Android 11) and need the device's power and thermal HALs;
// without them the hints are skipped.
#include <dirent.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <android/log.h>
#include <jni.h>

#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/cvar.h>

extern "C" void liberty_android_trim_archive_cache(int level);
extern "C" void liberty_android_get_archive_cache_stats(uint64_t* hits, uint64_t* misses,
                                                       uint64_t* resident_bytes);
extern "C" void liberty_android_set_audio_muted(int muted);
std::atomic<bool> g_liberty_libmain_audio_muted{false};

// Opt-in on flagship SoCs: Qualcomms ADPF HAL on Snapdragon 8 Gen 3 was observed
// downclocking big/prime cores when reporting per-thread CPU time against a
// fixed 30 ms budget during GPU-bound or 60 FPS workloads.
REXCVAR_DEFINE_BOOL(android_perf_hint, false, "GTA IV/Performance",
                    "Report each frame's work to Android's performance hint API so the CPU "
                    "clocks follow the frame budget instead of running at the maximum");
REXCVAR_DEFINE_DOUBLE(android_perf_hint_target_ms, 0.0, "GTA IV/Performance",
                      "Work time per frame the performance hint asks for in ms (0 = auto from "
                      "gta4_frame_limit)")
    .range(0.0, 33.0);
REXCVAR_DEFINE_BOOL(android_thermal_guard, false, "GTA IV/Performance",
                    "Lower the draw distance when Android forecasts thermal throttling and "
                    "restore it after the device has cooled down");
REXCVAR_DEFINE_DOUBLE(android_thermal_guard_hot_c, 78.0, "GTA IV/Performance",
                      "Thermal guard without thermal headroom: GPU temperature (C) that lowers "
                      "the draw distance")
    .range(50.0, 110.0);
REXCVAR_DEFINE_DOUBLE(android_thermal_guard_cool_c, 68.0, "GTA IV/Performance",
                      "Thermal guard without thermal headroom: GPU temperature (C) that restores "
                      "the draw distance")
    .range(40.0, 100.0);
REXCVAR_DEFINE_BOOL(android_benchmark_report, true, "GTA IV/Performance",
                    "Write silent session frame-time, audio, and archive cache summary to "
                    "last_benchmark.txt on pause or exit (no HUD overlay)");

REXCVAR_DECLARE(double, gta4_draw_distance_scale);
REXCVAR_DECLARE(uint32_t, gta4_frame_limit);

namespace {

std::atomic<int64_t> g_last_presented_frame_ns{0};

constexpr size_t kBenchBins = 512;
constexpr int64_t kBenchBinStepNs = 500'000;  // 0.5 ms per bin, 0..255.5+ ms
std::array<std::atomic<uint32_t>, kBenchBins> g_bench_hist_bins{};
std::atomic<uint64_t> g_bench_frames{0};
std::atomic<uint64_t> g_bench_sum_ns{0};
std::atomic<uint64_t> g_bench_over_16_7ms{0};
std::atomic<uint64_t> g_bench_over_33_3ms{0};
std::atomic<int64_t> g_bench_start_ms{0};
std::atomic<int32_t> g_bench_peak_gpu_decideg{-1000};

int64_t NowSteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

extern "C" __attribute__((visibility("default"))) void liberty_android_report_frame_ns(
    int64_t frame_ns) {
  if (frame_ns > 0) {
    g_last_presented_frame_ns.store(frame_ns, std::memory_order_relaxed);
    if (g_bench_start_ms.load(std::memory_order_relaxed) == 0) {
      int64_t expected = 0;
      g_bench_start_ms.compare_exchange_strong(expected, NowSteadyMs(), std::memory_order_relaxed);
    }
    const size_t bin = static_cast<size_t>(
        std::clamp<int64_t>(frame_ns / kBenchBinStepNs, 0, static_cast<int64_t>(kBenchBins - 1)));
    g_bench_hist_bins[bin].fetch_add(1, std::memory_order_relaxed);
    g_bench_frames.fetch_add(1, std::memory_order_relaxed);
    g_bench_sum_ns.fetch_add(static_cast<uint64_t>(frame_ns), std::memory_order_relaxed);
    if (frame_ns > 16'700'000) g_bench_over_16_7ms.fetch_add(1, std::memory_order_relaxed);
    if (frame_ns > 33'300'000) g_bench_over_33_3ms.fetch_add(1, std::memory_order_relaxed);
  }
}

namespace {

int64_t ComputePerfHintTargetNs(uint32_t fps_limit, double configured_ms) {
  if (configured_ms > 0.0) {
    return int64_t(configured_ms * 1e6);
  }
  switch (fps_limit) {
    case 30:
      return 29'000'000;
    case 40:
      return 22'000'000;
    case 60:
      return 14'500'000;
    case 120:
    case 0:
      return 7'500'000;
    default:
      return std::clamp<int64_t>(int64_t(900'000'000 / std::max(fps_limit, 1u)),
                                 7'500'000, 30'000'000);
  }
}

using APerformanceHintManager = struct APerformanceHintManager;
using APerformanceHintSession = struct APerformanceHintSession;
using AThermalManager = struct AThermalManager;

struct Api {
  APerformanceHintManager* (*get_manager)() = nullptr;
  APerformanceHintSession* (*create_session)(APerformanceHintManager*, const int32_t*, size_t,
                                             int64_t) = nullptr;
  int (*update_target)(APerformanceHintSession*, int64_t) = nullptr;
  int (*report_actual)(APerformanceHintSession*, int64_t) = nullptr;
  void (*close_session)(APerformanceHintSession*) = nullptr;
  AThermalManager* (*thermal_acquire)() = nullptr;
  float (*thermal_headroom)(AThermalManager*, int) = nullptr;
};

Api LoadApi() {
  Api api;
  void* library = dlopen("libandroid.so", RTLD_NOW);
  if (!library) return api;
  const auto find = [library](auto& function, const char* name) {
    function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(dlsym(library, name));
  };
  find(api.get_manager, "APerformanceHint_getManager");
  find(api.create_session, "APerformanceHint_createSession");
  find(api.update_target, "APerformanceHint_updateTargetWorkDuration");
  find(api.report_actual, "APerformanceHint_reportActualWorkDuration");
  find(api.close_session, "APerformanceHint_closeSession");
  find(api.thermal_acquire, "AThermal_acquireManager");
  find(api.thermal_headroom, "AThermal_getThermalHeadroom");
  return api;
}

// CPU time a thread of this process has used (CPUCLOCK_SCHED, per thread).
int64_t ThreadCpuNanoseconds(pid_t tid) {
  const clockid_t clock = clockid_t((~unsigned(tid) << 3) | 6u);
  timespec time{};
  if (clock_gettime(clock, &time) != 0) return -1;
  return int64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

// The busiest threads over the last interval, by CPU time.
// Adreno GPU temperature in degrees C (kgsl reports millidegrees); NaN if absent.
float GpuTemperature() {
  float value = __builtin_nanf("");
  if (FILE* file = std::fopen("/sys/class/kgsl/kgsl-3d0/temp", "r")) {
    long raw = 0;
    if (std::fscanf(file, "%ld", &raw) == 1) value = raw > 1000 ? float(raw) / 1000.0f : float(raw);
    std::fclose(file);
  }
  return value;
}

std::vector<pid_t> BusiestThreads(std::unordered_map<pid_t, int64_t>& previous, size_t count) {
  std::vector<std::pair<int64_t, pid_t>> usage;
  std::unordered_map<pid_t, int64_t> current;
  if (DIR* directory = opendir("/proc/self/task")) {
    while (dirent* entry = readdir(directory)) {
      const pid_t tid = pid_t(std::atoi(entry->d_name));
      if (tid <= 0) continue;
      const int64_t time = ThreadCpuNanoseconds(tid);
      if (time < 0) continue;
      current[tid] = time;
      const auto old = previous.find(tid);
      if (old != previous.end() && time > old->second) usage.emplace_back(time - old->second, tid);
    }
    closedir(directory);
  }
  previous.swap(current);
  std::sort(usage.rbegin(), usage.rend());
  std::vector<pid_t> result;
  for (size_t i = 0; i < usage.size() && i < count; ++i) {
    // Threads that used under 5% of the interval carry no frame work.
    if (usage[i].first < 100'000'000) break;
    result.push_back(usage[i].second);
  }
  std::sort(result.begin(), result.end());
  return result;
}

void PowerLoop() {
  const Api api = LoadApi();
  const bool hints = api.get_manager && api.create_session && api.update_target &&
                     api.report_actual && api.close_session;
  // AThermal_acquireManager is API 30, AThermal_getThermalHeadroom API 31:
  // Android 11 has the manager without the headroom (issue #58).
  AThermalManager* thermal =
      api.thermal_acquire && api.thermal_headroom ? api.thermal_acquire() : nullptr;
  APerformanceHintManager* manager = hints ? api.get_manager() : nullptr;
  __android_log_print(ANDROID_LOG_WARN, "HashCity", "power: performance hints %s, thermal headroom %s",
                      manager ? "available" : "unavailable", thermal ? "available" : "unavailable");

  using Clock = std::chrono::steady_clock;
  constexpr auto kRankInterval = std::chrono::seconds(2);
  APerformanceHintSession* session = nullptr;
  std::vector<pid_t> threads;
  std::vector<int64_t> thread_times;
  std::unordered_map<pid_t, int64_t> rank_times;
  int64_t target_ns = 0;
  auto next_rank = Clock::now();
  auto next_tick = Clock::now() + std::chrono::microseconds(33333);
  auto next_log = Clock::now() + std::chrono::seconds(10);
  float headroom = __builtin_nanf("");
  float gpu_temperature = __builtin_nanf("");
  int guard_stage = 0;
  double guard_saved_scale = 0.0;  // the draw distance the guard lowered; 0 = not lowered
  uint32_t guard_saved_env_interval = 0;
  double reported_sum_ms = 0.0;
  uint32_t reported = 0;

  for (;;) {
    std::this_thread::sleep_until(next_tick);
    const auto now = Clock::now();
    const uint32_t fps_limit = REXCVAR_GET(gta4_frame_limit);
    const bool enabled = manager && REXCVAR_GET(android_perf_hint);
    const auto period = (!enabled && !session)
                            ? std::chrono::microseconds(250'000)
                            : fps_limit == 60
                                  ? std::chrono::microseconds(16666)
                                  : fps_limit == 40
                                        ? std::chrono::microseconds(25000)
                                        : (fps_limit == 0 || fps_limit >= 120)
                                              ? std::chrono::microseconds(8333)
                                              : std::chrono::microseconds(33333);
    next_tick += period;
    if (next_tick < now) next_tick = now + period;  // fell behind (suspended): resynchronize

    if (!enabled && session) {
      api.close_session(session);
      session = nullptr;
      threads.clear();
      thread_times.clear();
    }

    if (now >= next_rank) {
      next_rank = now + kRankInterval;
      if (enabled) {
        const std::vector<pid_t> busiest = BusiestThreads(rank_times, 4);
        if (busiest != threads) {
          if (session) api.close_session(session);
          session = nullptr;
          threads = busiest;
          thread_times.assign(threads.size(), -1);
          if (!threads.empty()) {
            std::vector<int32_t> ids(threads.begin(), threads.end());
            target_ns = ComputePerfHintTargetNs(fps_limit, REXCVAR_GET(android_perf_hint_target_ms));
            session = api.create_session(manager, ids.data(), ids.size(), target_ns);
          }
        }
      }
      const bool thermal_guard_enabled = REXCVAR_GET(android_thermal_guard);
      const bool benchmark_enabled = REXCVAR_GET(android_benchmark_report);
      if (benchmark_enabled || thermal_guard_enabled || guard_stage != 0) {
        gpu_temperature = GpuTemperature();
        if (std::isfinite(gpu_temperature)) {
          const int32_t decideg = static_cast<int32_t>(std::lround(gpu_temperature * 10.0f));
          int32_t prev = g_bench_peak_gpu_decideg.load(std::memory_order_relaxed);
          while (decideg > prev &&
                 !g_bench_peak_gpu_decideg.compare_exchange_weak(
                     prev, decideg, std::memory_order_relaxed)) {
          }
        }
      }
      if (thermal) {
        headroom = api.thermal_headroom(thermal, 10);  // 10 s ahead
      }
      if (thermal_guard_enabled || guard_stage != 0) {
        bool stage2 = false, stage1 = false, cool = false;
        if (std::isfinite(headroom)) {
          stage2 = headroom >= 0.90f;
          stage1 = headroom >= 0.80f;
          cool = headroom <= 0.68f;
        } else if (std::isfinite(gpu_temperature)) {
          const double hot_c = REXCVAR_GET(android_thermal_guard_hot_c);
          const double cool_c = REXCVAR_GET(android_thermal_guard_cool_c);
          stage2 = gpu_temperature >= hot_c;
          stage1 = gpu_temperature >= (hot_c - 6.0);
          cool = gpu_temperature <= cool_c;
        }
        if (thermal_guard_enabled) {
          const int wanted_stage =
              stage2 ? 2 : (stage1 ? std::max(guard_stage, 1) : (cool ? 0 : guard_stage));
          if (wanted_stage > guard_stage) {
            if (guard_stage == 0) {
              guard_saved_scale = REXCVAR_GET(gta4_draw_distance_scale);
              const std::string env_s =
                  rex::cvar::GetFlagByName("gta4_native_environment_reflection_interval");
              const long parsed_env = env_s.empty() ? 1 : std::strtol(env_s.c_str(), nullptr, 10);
              guard_saved_env_interval = static_cast<uint32_t>(std::clamp<long>(parsed_env, 1, 16));
            }
            const double scaled = wanted_stage == 1 ? std::max(0.60, guard_saved_scale * 0.85)
                                                    : std::max(0.50, guard_saved_scale * 0.70);
            const double target_scale = std::min(guard_saved_scale, scaled);
            const uint32_t target_env = std::max<uint32_t>(guard_saved_env_interval,
                                                           wanted_stage == 1 ? 2u : 3u);
            rex::cvar::SetFlagByName("gta4_draw_distance_scale", std::to_string(target_scale));
            rex::cvar::SetFlagByName("gta4_native_environment_reflection_interval",
                                     std::to_string(target_env));
            guard_stage = wanted_stage;
            __android_log_print(ANDROID_LOG_WARN, "HashCity",
                                "thermal-guard: stage %d headroom %.2f gpu %.1fC, draw %.2f -> %.2f, env %u",
                                guard_stage, headroom, gpu_temperature, guard_saved_scale,
                                target_scale, target_env);
          } else if (guard_stage > 0 && wanted_stage == 0) {
            rex::cvar::SetFlagByName("gta4_draw_distance_scale", std::to_string(guard_saved_scale));
            rex::cvar::SetFlagByName("gta4_native_environment_reflection_interval",
                                     std::to_string(guard_saved_env_interval));
            __android_log_print(ANDROID_LOG_WARN, "HashCity",
                                "thermal-guard: stage 0 headroom %.2f gpu %.1fC, restored draw %.2f, env %u",
                                headroom, gpu_temperature, guard_saved_scale,
                                guard_saved_env_interval);
            guard_stage = 0;
            guard_saved_scale = 0.0;
          }
        } else if (guard_stage != 0) {
          rex::cvar::SetFlagByName("gta4_draw_distance_scale", std::to_string(guard_saved_scale));
          rex::cvar::SetFlagByName("gta4_native_environment_reflection_interval",
                                   std::to_string(guard_saved_env_interval));
          guard_stage = 0;
          guard_saved_scale = 0.0;
        }
      }
    }

    if (session) {
      const int64_t wanted =
          ComputePerfHintTargetNs(fps_limit, REXCVAR_GET(android_perf_hint_target_ms));
      if (wanted != target_ns) {
        target_ns = wanted;
        api.update_target(session, target_ns);
      }
      // Measure both critical-path CPU time and real presented frame duration so
      // GPU-bound or lock-waiting frames are never misread as "easy idle work".
      int64_t cpu_work = 0;
      for (size_t i = 0; i < threads.size(); ++i) {
        const int64_t time = ThreadCpuNanoseconds(threads[i]);
        if (time >= 0 && thread_times[i] >= 0) cpu_work = std::max(cpu_work, time - thread_times[i]);
        thread_times[i] = time;
      }
      const int64_t wall_frame_ns =
          g_last_presented_frame_ns.exchange(0, std::memory_order_relaxed);
      const int64_t work = std::min<int64_t>(std::max(cpu_work, wall_frame_ns), target_ns * 2);
      if (work > 0) {
        api.report_actual(session, work);
        reported_sum_ms += double(work) / 1e6;
        ++reported;
      }
    }

    if (now >= next_log) {
      next_log = now + std::chrono::seconds(10);
      std::string ids;
      for (pid_t tid : threads) ids += (ids.empty() ? "" : ",") + std::to_string(tid);
      __android_log_print(ANDROID_LOG_WARN, "HashCity",
                          "power: headroom=%.2f gpu=%.1fC hint=%s work=%.1fms/target %.1fms "
                          "threads=%s%s",
                          headroom, gpu_temperature, session ? "on" : "off",
                          reported ? reported_sum_ms / reported : 0.0, double(target_ns) / 1e6,
                          ids.c_str(), guard_saved_scale ? " guard=lowered" : "");
      reported_sum_ms = 0.0;
      reported = 0;
    }
  }
}

const bool g_power_started = [] {
  std::thread(PowerLoop).detach();
  return true;
}();

double PercentileFromHistogram(const std::array<uint32_t, kBenchBins>& bins, uint64_t total,
                               double quantile) {
  if (total == 0) return 0.0;
  const uint64_t target = std::max<uint64_t>(
      1, static_cast<uint64_t>(std::ceil(static_cast<double>(total) * quantile)));
  uint64_t accum = 0;
  for (size_t i = 0; i < kBenchBins; ++i) {
    accum += bins[i];
    if (accum >= target) {
      return (static_cast<double>(i) + 0.5) * 0.5;
    }
  }
  return static_cast<double>(kBenchBins) * 0.5;
}

}  // namespace

extern "C" __attribute__((visibility("default"))) void liberty_android_flush_benchmark_report(
    const char* upscaler, const char* aa_mode, uint32_t fps_limit) {
  static std::mutex s_flush_mutex;
  std::lock_guard<std::mutex> lock(s_flush_mutex);
  if (!REXCVAR_GET(android_benchmark_report)) return;
  const uint64_t frames = g_bench_frames.load(std::memory_order_relaxed);
  if (frames < 5) {
    __android_log_print(ANDROID_LOG_INFO, "HashCity",
                        "benchmark: skipped (only %llu frames recorded)",
                        static_cast<unsigned long long>(frames));
    return;
  }

  std::array<uint32_t, kBenchBins> bins{};
  uint64_t hist_total = 0;
  for (size_t i = 0; i < kBenchBins; ++i) {
    bins[i] = g_bench_hist_bins[i].load(std::memory_order_relaxed);
    hist_total += bins[i];
  }
  if (hist_total == 0) return;

  const uint64_t sum_ns = g_bench_sum_ns.load(std::memory_order_relaxed);
  const double avg_ms = (static_cast<double>(sum_ns) / static_cast<double>(frames)) / 1e6;
  const double avg_fps = avg_ms > 0.0 ? 1000.0 / avg_ms : 0.0;
  const double p50_ms = PercentileFromHistogram(bins, hist_total, 0.50);
  const double p95_ms = PercentileFromHistogram(bins, hist_total, 0.95);
  const double p99_ms = PercentileFromHistogram(bins, hist_total, 0.99);
  const double low1_fps = p99_ms > 0.0 ? 1000.0 / p99_ms : 0.0;
  const uint64_t over16 = g_bench_over_16_7ms.load(std::memory_order_relaxed);
  const uint64_t over33 = g_bench_over_33_3ms.load(std::memory_order_relaxed);
  const double pct16 = 100.0 * static_cast<double>(over16) / static_cast<double>(frames);
  const double pct33 = 100.0 * static_cast<double>(over33) / static_cast<double>(frames);

  const int64_t start_ms = g_bench_start_ms.load(std::memory_order_relaxed);
  const double duration_s =
      start_ms > 0 ? std::max(0.0, static_cast<double>(NowSteadyMs() - start_ms) / 1000.0) : 0.0;

  const int32_t peak_decideg = g_bench_peak_gpu_decideg.load(std::memory_order_relaxed);
  char gpu_buf[32];
  if (peak_decideg > -500) {
    std::snprintf(gpu_buf, sizeof(gpu_buf), "%.1f C", static_cast<double>(peak_decideg) / 10.0);
  } else {
    std::snprintf(gpu_buf, sizeof(gpu_buf), "n/a");
  }

  const uint64_t audio_filled = rex::audio::sdl::GetAudioFilledBlockCount();
  const uint64_t audio_underruns = rex::audio::sdl::GetAudioUnderrunBlockCount();

  uint64_t cache_hits = 0, cache_misses = 0, cache_bytes = 0;
  liberty_android_get_archive_cache_stats(&cache_hits, &cache_misses, &cache_bytes);
  const uint64_t cache_total = cache_hits + cache_misses;
  const double hit_pct =
      cache_total > 0 ? 100.0 * static_cast<double>(cache_hits) / static_cast<double>(cache_total) : 0.0;

  const char* app_dir_env = std::getenv("HASHCITY_APP_DIR");
  const char* base = std::getenv("XDG_DATA_HOME");
  if (!base || !base[0]) base = std::getenv("HOME");
  std::string dir = (app_dir_env && app_dir_env[0])
                        ? std::string(app_dir_env)
                        : ((base && base[0]) ? (std::string(base) + "/HashCity")
                                             : "/sdcard/gtaiv/HashCity");
  std::error_code dir_ec;
  std::filesystem::create_directories(dir, dir_ec);
  const std::string final_path = dir + "/last_benchmark.txt";
  const std::string tmp_path = final_path + ".tmp";

  std::FILE* fp = std::fopen(tmp_path.c_str(), "w");
  if (!fp) return;
  std::fprintf(fp,
               "HashCity Session Benchmark\n"
               "==========================\n"
               "Upscaler       : %s\n"
               "Anti-aliasing  : %s\n"
               "Frame limit    : %u\n"
               "Duration       : %.1f s (%llu frames)\n"
               "Average FPS    : %.1f FPS (%.2f ms)\n"
               "1%% Low FPS     : %.1f FPS (P99 %.2f ms)\n"
               "Frame P50/P95  : %.2f ms / %.2f ms\n"
               "Stutters >16.7 : %llu (%.2f%%)\n"
               "Stutters >33.3 : %llu (%.2f%%)\n"
               "Peak GPU Temp  : %s\n"
               "Audio Blocks   : %llu filled, %llu underruns\n"
               "Archive Cache  : %llu hits / %llu reads (%.1f%%), %llu MB resident\n",
               (upscaler && upscaler[0]) ? upscaler : "default",
               (aa_mode && aa_mode[0]) ? aa_mode : "default",
               fps_limit,
               duration_s, static_cast<unsigned long long>(frames),
               avg_fps, avg_ms,
               low1_fps, p99_ms,
               p50_ms, p95_ms,
               static_cast<unsigned long long>(over16), pct16,
               static_cast<unsigned long long>(over33), pct33,
               gpu_buf,
               static_cast<unsigned long long>(audio_filled),
               static_cast<unsigned long long>(audio_underruns),
               static_cast<unsigned long long>(cache_hits),
               static_cast<unsigned long long>(cache_total),
               hit_pct,
               static_cast<unsigned long long>(cache_bytes >> 20));
  std::fclose(fp);
  std::rename(tmp_path.c_str(), final_path.c_str());
  __android_log_print(ANDROID_LOG_INFO, "HashCity",
                      "benchmark: wrote %s (%.1f FPS, %.2f ms, %llu frames, cache %.1f%%)",
                      final_path.c_str(), avg_fps, avg_ms,
                      static_cast<unsigned long long>(frames), hit_pct);
}

extern "C" __attribute__((visibility("default"))) void JNICALL
Java_com_hashcity_HashCityActivity_nativeTrimArchiveCache(JNIEnv*, jclass, jint level) {
  liberty_android_trim_archive_cache(static_cast<int>(level));
}

extern "C" __attribute__((visibility("default"))) void JNICALL
Java_com_hashcity_HashCityActivity_nativeFlushBenchmarkReport(JNIEnv*, jclass) {
  const std::string up = rex::cvar::GetFlagByName("gta4_native_upscaler");
  const std::string aa = rex::cvar::GetFlagByName("gta4_native_anti_aliasing");
  liberty_android_flush_benchmark_report(up.c_str(), aa.c_str(), REXCVAR_GET(gta4_frame_limit));
}

extern "C" __attribute__((visibility("default"))) void JNICALL
Java_com_hashcity_HashCityActivity_nativeSetAudioMuted(JNIEnv*, jclass, jboolean muted) {
  const bool m = (muted != JNI_FALSE);
  const bool prev = g_liberty_libmain_audio_muted.exchange(m, std::memory_order_relaxed);
  liberty_android_set_audio_muted(m ? 1 : 0);
  if (prev != m) {
    __android_log_print(ANDROID_LOG_INFO, "HashCity", "audio-mute-skip: muted=%d", m ? 1 : 0);
  }
}
