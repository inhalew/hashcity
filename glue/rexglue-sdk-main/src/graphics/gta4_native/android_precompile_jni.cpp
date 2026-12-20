#include "graphics_system.h"

#include <jni.h>
#include <android/log.h>

#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>

namespace {

std::mutex g_precompile_mutex;
rex::graphics::gta4_native::Gta4NativeGraphicsSystem::OfflinePrecompileProgress g_progress;

std::string FromJava(JNIEnv* env, jstring value) {
  if (!value) return {};
  const char* chars = env->GetStringUTFChars(value, nullptr);
  if (!chars) return {};
  std::string out(chars);
  env->ReleaseStringUTFChars(value, chars);
  return out;
}

std::string JsonEscape(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 8);
  for (unsigned char c : value) {
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          constexpr char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out += kHex[c >> 4];
          out += kHex[c & 15];
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  return out;
}

}  // namespace

extern "C" {

JNIEXPORT jstring JNICALL Java_com_hashcity_PrecompileBridge_nativePrecompileGraphics(
    JNIEnv* env, jclass, jstring cache_root_value, jstring resources_dir_value,
    jboolean include_temporal, jboolean clear_old_driver_caches) {
  std::unique_lock lock(g_precompile_mutex, std::try_to_lock);
  if (!lock.owns_lock()) {
    return env->NewStringUTF("{\"ok\":false,\"error\":\"Precompilation already running\"}");
  }
  const std::filesystem::path cache_root(FromJava(env, cache_root_value));
  const std::filesystem::path resources_dir(FromJava(env, resources_dir_value));

  g_progress.done.store(0, std::memory_order_relaxed);
  g_progress.total.store(1, std::memory_order_relaxed);
  g_progress.shaders_warmed.store(0, std::memory_order_relaxed);
  g_progress.pipelines_compiled.store(0, std::memory_order_relaxed);
  g_progress.recipes_total.store(0, std::memory_order_relaxed);
  g_progress.cancel_requested.store(false, std::memory_order_relaxed);
  g_progress.phase.store(1, std::memory_order_release);

  const auto report =
      rex::graphics::gta4_native::Gta4NativeGraphicsSystem::RunOfflinePrecompile(
          cache_root, resources_dir, include_temporal == JNI_TRUE,
          clear_old_driver_caches == JNI_TRUE, g_progress);

  __android_log_print(
      ANDROID_LOG_INFO, "HashCityPrecompile",
      "nativePrecompileGraphics ok=%d shaders=%u/%u temporal=%u pipelines=%u/%u cache=%lluB ms=%llu err=%s",
      report.ok ? 1 : 0, report.shaders_warmed, report.shaders_total, report.temporal_warmed,
      report.pipelines_compiled, report.recipes_loaded,
      static_cast<unsigned long long>(report.pipeline_cache_bytes),
      static_cast<unsigned long long>(report.elapsed_ms), report.error.c_str());
  const std::string json =
      std::string("{\"ok\":") + (report.ok ? "true" : "false") +
      ",\"error\":\"" + JsonEscape(report.error) + "\"" +
      ",\"driver\":\"" + JsonEscape(report.driver_id) + "\"" +
      ",\"shadersWarmed\":" + std::to_string(report.shaders_warmed) +
      ",\"shadersTotal\":" + std::to_string(report.shaders_total) +
      ",\"temporalWarmed\":" + std::to_string(report.temporal_warmed) +
      ",\"pipelinesCompiled\":" + std::to_string(report.pipelines_compiled) +
      ",\"recipesLoaded\":" + std::to_string(report.recipes_loaded) +
      ",\"pipelineCacheBytes\":" + std::to_string(report.pipeline_cache_bytes) +
      ",\"elapsedMs\":" + std::to_string(report.elapsed_ms) + "}";
  return env->NewStringUTF(json.c_str());
}

JNIEXPORT jlongArray JNICALL Java_com_hashcity_PrecompileBridge_nativeGetProgress(
    JNIEnv* env, jclass) {
  jlongArray arr = env->NewLongArray(6);
  if (!arr) return nullptr;
  const jlong values[6] = {
      static_cast<jlong>(g_progress.phase.load(std::memory_order_acquire)),
      static_cast<jlong>(g_progress.done.load(std::memory_order_relaxed)),
      static_cast<jlong>(g_progress.total.load(std::memory_order_relaxed)),
      static_cast<jlong>(g_progress.shaders_warmed.load(std::memory_order_relaxed)),
      static_cast<jlong>(g_progress.pipelines_compiled.load(std::memory_order_relaxed)),
      static_cast<jlong>(g_progress.recipes_total.load(std::memory_order_relaxed)),
  };
  env->SetLongArrayRegion(arr, 0, 6, values);
  return arr;
}

JNIEXPORT void JNICALL Java_com_hashcity_PrecompileBridge_nativeCancel(JNIEnv*, jclass) {
  g_progress.cancel_requested.store(true, std::memory_order_release);
}

}  // extern "C"
