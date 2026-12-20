// The game installer for the Android launcher (com.hashcity.Installer).
//
// libliberty_install.so carries the same source inspection and installation
// code the in-game ImGui installer runs (src/install), without the rest of the
// title, so the launcher can check sources and install the game before the
// game process ever starts. One installation at a time; its progress lives in
// process-wide atomics the launcher polls.
#include <jni.h>

#include <android/log.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "install/gta4_installer.h"
#include "install/gta4_source_inspector.h"
#include "rpf_button_prompts.h"

namespace {

constexpr const char* kTag = "HashCityInstall";

std::mutex g_install_mutex;
gta4::install::Progress g_progress;

std::string FromJava(JNIEnv* env, jstring value) {
  if (!value) return {};
  const char* chars = env->GetStringUTFChars(value, nullptr);
  if (!chars) return {};
  std::string result(chars);
  env->ReleaseStringUTFChars(value, chars);
  return result;
}

jstring ToJava(JNIEnv* env, const std::string& value) { return env->NewStringUTF(value.c_str()); }

std::string JsonEscape(const std::string& value) {
  std::string out;
  for (unsigned char c : value) {
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          constexpr char hex[] = "0123456789abcdef";
          out += "\\u00";
          out += hex[c >> 4];
          out += hex[c & 15];
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  return out;
}

}  // namespace

extern "C" {

// {"supported":bool,"summary":"...","diagnostics":"..."} for a base-game source.
JNIEXPORT jstring JNICALL Java_com_hashcity_Installer_nativeInspect(JNIEnv* env, jclass,
                                                                    jstring path_value) {
  try {
    const std::string path = FromJava(env, path_value);
    const auto inspection = gta4::install::InspectGameSource(std::filesystem::path(path));
    const std::string json =
        std::string("{\"supported\":") + (inspection.supported() ? "true" : "false") +
        ",\"summary\":\"" + JsonEscape(gta4::install::FormatGameSourceInspection(inspection)) +
        "\",\"diagnostics\":\"" + JsonEscape(gta4::install::FormatGameSourceDiagnostics(inspection)) +
        "\"}";
    return ToJava(env, json);
  } catch (const std::exception& e) {
    return ToJava(env, std::string("{\"supported\":false,\"summary\":\"") +
                           JsonEscape(e.what()) + "\",\"diagnostics\":\"\"}");
  } catch (...) {
    return ToJava(env, "{\"supported\":false,\"summary\":\"Inspection error\",\"diagnostics\":\"\"}");
  }
}

// Empty when the game under game_root can start, otherwise the reason.
JNIEXPORT jstring JNICALL Java_com_hashcity_Installer_nativeInstallState(JNIEnv* env, jclass,
                                                                         jstring root_value) {
  try {
    std::string reason;
    const bool ready =
        gta4::install::IsInstallReady(std::filesystem::path(FromJava(env, root_value)), &reason);
    return ToJava(env, ready ? std::string() : (reason.empty() ? "not installed" : reason));
  } catch (const std::exception& e) {
    return ToJava(env, e.what());
  } catch (...) {
    return ToJava(env, "Install state check failed");
  }
}

// Installs into install_root (the game lands in install_root/game).
// Blocks; empty result on success, the error otherwise.
JNIEXPORT jstring JNICALL Java_com_hashcity_Installer_nativeInstall(
    JNIEnv* env, jclass, jstring game_value, jstring update_value, jstring tlad_value,
    jstring tbogt_value, jstring root_value) {
  try {
    std::unique_lock lock(g_install_mutex, std::try_to_lock);
    if (!lock.owns_lock()) return ToJava(env, "An installation is already running.");
    gta4::install::Selection selection;
    selection.game_source = FromJava(env, game_value);
    selection.update_source = FromJava(env, update_value);
    const std::string tlad = FromJava(env, tlad_value);
    const std::string tbogt = FromJava(env, tbogt_value);
    if (!tlad.empty()) selection.dlc_sources.push_back({gta4::install::Episode::kTlad, tlad});
    if (!tbogt.empty()) selection.dlc_sources.push_back({gta4::install::Episode::kTbogt, tbogt});
    const std::filesystem::path root(FromJava(env, root_value));

    g_progress.copied_bytes = 0;
    g_progress.total_bytes = 0;
    g_progress.cancel_requested = false;
    __android_log_print(ANDROID_LOG_INFO, kTag, "install: game=%s update=%s root=%s",
                        selection.game_source.c_str(), selection.update_source.c_str(),
                        root.c_str());
    const auto result = gta4::install::Install(selection, root, g_progress);
    if (result.success) {
      __android_log_print(ANDROID_LOG_INFO, kTag, "install: done");
      return ToJava(env, "");
    }
    __android_log_print(ANDROID_LOG_ERROR, kTag, "install: failed: %s", result.error.c_str());
    return ToJava(env, result.error.empty() ? "The installation failed." : result.error);
  } catch (const std::exception& e) {
    return ToJava(env, e.what());
  } catch (...) {
    return ToJava(env, "Unexpected installer exception.");
  }
}

// {copied, total} bytes of the running installation.
JNIEXPORT jlongArray JNICALL Java_com_hashcity_Installer_nativeProgress(JNIEnv* env, jclass) {
  jlongArray out = env->NewLongArray(2);
  if (!out) return nullptr;
  const jlong values[2] = {
      static_cast<jlong>(g_progress.copied_bytes.load(std::memory_order_relaxed)),
      static_cast<jlong>(g_progress.total_bytes.load(std::memory_order_relaxed))};
  env->SetLongArrayRegion(out, 0, 2, values);
  return out;
}

JNIEXPORT void JNICALL Java_com_hashcity_Installer_nativeCancel(JNIEnv*, jclass) {
  g_progress.cancel_requested = true;
}

JNIEXPORT jboolean JNICALL Java_com_hashcity_PrecompileBridge_nativePrebuildButtonPrompts(
    JNIEnv* env, jclass, jstring game_root_value, jstring cache_root_value, jstring variant_value) {
  try {
    const std::filesystem::path game_root(FromJava(env, game_root_value));
    const std::filesystem::path cache_root(FromJava(env, cache_root_value));
    std::string variant = FromJava(env, variant_value);
    if (variant.empty()) variant = "xbox360";
    return gta4::button_prompts::PrebuildForVariant(game_root, cache_root, variant) ? JNI_TRUE
                                                                                    : JNI_FALSE;
  } catch (...) {
    return JNI_FALSE;
  }
}

// RPF scanner & resident audio OS page-cache prefetcher.
// Scans gameRoot and dlcRoot for *.rpf archives, validates RPF2/RPF3 headers and
// sizes, touches resident small audio archives with posix_fadvise(POSIX_FADV_WILLNEED),
// and optionally writes a JSON archive index cache to out_index_path.
JNIEXPORT jstring JNICALL Java_com_hashcity_Installer_nativeInspectRpfArchives(
    JNIEnv* env, jclass, jstring game_root_value, jstring dlc_root_value, jstring out_index_path) {
  try {
  const std::filesystem::path game_root(FromJava(env, game_root_value));
  const std::filesystem::path dlc_root(FromJava(env, dlc_root_value));
  const std::filesystem::path index_path(FromJava(env, out_index_path));

  struct RpfScanEntry {
    std::string rel;
    std::string category;
    uint64_t size = 0;
    uint32_t entries = 0;
    bool valid = false;
    std::string reason;
  };
  std::vector<RpfScanEntry> scanned;
  std::map<std::string, uint32_t> category_counts;
  uint64_t total_bytes = 0;
  uint32_t total = 0, valid = 0, corrupt = 0, audio_total = 0, audio_valid = 0;

  auto scan_root = [&](const std::filesystem::path& root, const char* root_prefix) {
    std::error_code ec;
    if (root.empty() || !std::filesystem::is_directory(root, ec)) return;
    std::vector<std::filesystem::path> files;
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (!ec && it != end) {
      std::error_code f_ec;
      if (it->is_regular_file(f_ec) && !f_ec) {
        std::string ext = it->path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".rpf") files.push_back(it->path());
      }
      it.increment(ec);
      if (ec) ec.clear();
    }
    std::sort(files.begin(), files.end());
    for (const auto& path : files) {
      std::error_code rel_ec;
      std::string rel = std::string(root_prefix) + "/" +
                        std::filesystem::relative(path, root, rel_ec).generic_string();
      std::string lower_rel = rel;
      std::transform(lower_rel.begin(), lower_rel.end(), lower_rel.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      std::string fname = path.filename().string();
      std::transform(fname.begin(), fname.end(), fname.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      std::string category = "base";
      if (lower_rel.find("/tlad/") != std::string::npos) category = "tlad";
      else if (lower_rel.find("/tbogt/") != std::string::npos) category = "tbogt";
      else if (lower_rel.find("audio/sfx/radio_") != std::string::npos) category = "radio";
      else if (lower_rel.find("audio/") != std::string::npos) category = "audio";
      else if (lower_rel.find("models/") != std::string::npos) category = "models";

      RpfScanEntry item{};
      item.rel = std::move(rel);
      item.category = category;
      std::error_code sz_ec;
      item.size = std::filesystem::file_size(path, sz_ec);
      if (!sz_ec) total_bytes += item.size;
      const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd < 0 || sz_ec || item.size < 0x800) {
        if (fd >= 0) close(fd);
        item.reason = fd < 0 ? "unreadable" : "truncated (<2KB header)";
      } else {
        uint8_t hdr[20]{};
        const ssize_t nread = pread(fd, hdr, sizeof(hdr), 0);
        if (nread != 20) {
          item.reason = "header read error";
        } else {
          const uint32_t magic = static_cast<uint32_t>(hdr[0]) |
                                 (static_cast<uint32_t>(hdr[1]) << 8) |
                                 (static_cast<uint32_t>(hdr[2]) << 16) |
                                 (static_cast<uint32_t>(hdr[3]) << 24);
          const uint32_t toc_size = static_cast<uint32_t>(hdr[4]) |
                                    (static_cast<uint32_t>(hdr[5]) << 8) |
                                    (static_cast<uint32_t>(hdr[6]) << 16) |
                                    (static_cast<uint32_t>(hdr[7]) << 24);
          const uint32_t entries = static_cast<uint32_t>(hdr[8]) |
                                   (static_cast<uint32_t>(hdr[9]) << 8) |
                                   (static_cast<uint32_t>(hdr[10]) << 16) |
                                   (static_cast<uint32_t>(hdr[11]) << 24);
          item.entries = entries;
          if (magic != 0x32465052u && magic != 0x33465052u) {
            item.reason = "bad RPF magic";
          } else if (!toc_size || !entries || entries > 1000000u ||
                     uint64_t(0x800) + toc_size > item.size) {
            item.reason = "truncated TOC";
          } else {
            item.valid = true;
            // Warm resident & fast-lookup audio banks into OS page cache.
            if (fname == "general.rpf" || fname == "gps.rpf" ||
                fname == "police_scanner.rpf" || fname == "resident.rpf") {
              posix_fadvise(fd, 0, static_cast<off_t>(std::min<uint64_t>(item.size, 256u * 1024u)),
                            POSIX_FADV_WILLNEED);
            }
          }
        }
        close(fd);
      }

      ++total;
      category_counts[category]++;
      if (item.valid) ++valid;
      else ++corrupt;
      if (category == "audio" || category == "radio") {
        ++audio_total;
        if (item.valid) ++audio_valid;
      }
      scanned.push_back(std::move(item));
    }
  };

  scan_root(game_root, "game");
  scan_root(dlc_root, "dlc");

  std::error_code ec;
  const bool has_xex = std::filesystem::is_regular_file(game_root / "default.xex", ec) ||
                       std::filesystem::is_regular_file(game_root / "update" / "default.xex", ec);
  const bool has_tlad = std::filesystem::is_regular_file(dlc_root / "TLAD" / "setup2.xml", ec) &&
                        std::filesystem::is_regular_file(dlc_root / "TLAD" / "content.dat", ec);
  const bool has_tbogt = std::filesystem::is_regular_file(dlc_root / "TBOGT" / "setup2.xml", ec) &&
                         std::filesystem::is_regular_file(dlc_root / "TBOGT" / "content.dat", ec);

  std::string json;
  json.reserve(4096 + scanned.size() * 96);
  json += "{\"ok\":";
  json += (corrupt == 0 && total > 0 && has_xex) ? "true" : "false";
  json += ",\"total\":" + std::to_string(total);
  json += ",\"valid\":" + std::to_string(valid);
  json += ",\"corrupt\":" + std::to_string(corrupt);
  json += ",\"totalBytes\":" + std::to_string(total_bytes);
  json += ",\"audioTotal\":" + std::to_string(audio_total);
  json += ",\"audioValid\":" + std::to_string(audio_valid);
  json += ",\"hasXex\":" + std::string(has_xex ? "true" : "false");
  json += ",\"tlad\":" + std::string(has_tlad ? "true" : "false");
  json += ",\"tbogt\":" + std::string(has_tbogt ? "true" : "false");
  json += ",\"categories\":{";
  bool first_cat = true;
  for (const auto& [cat, cnt] : category_counts) {
    if (!first_cat) json += ',';
    first_cat = false;
    json += "\"" + JsonEscape(cat) + "\":" + std::to_string(cnt);
  }
  json += "},\"corruptFiles\":[";
  bool first_corrupt = true;
  for (const auto& s : scanned) {
    if (s.valid) continue;
    if (!first_corrupt) json += ',';
    first_corrupt = false;
    json += "\"" + JsonEscape(s.rel + " (" + s.reason + ")") + "\"";
  }
  json += "],\"archives\":[";
  for (size_t i = 0; i < scanned.size(); ++i) {
    if (i) json += ',';
    const auto& s = scanned[i];
    json += "{\"p\":\"" + JsonEscape(s.rel) + "\",\"c\":\"" + s.category +
            "\",\"s\":" + std::to_string(s.size) + ",\"e\":" + std::to_string(s.entries) +
            ",\"v\":" + (s.valid ? "true" : "false") + "}";
  }
  json += "]}";

  if (!index_path.empty()) {
    std::error_code dir_ec;
    if (!index_path.parent_path().empty()) {
      std::filesystem::create_directories(index_path.parent_path(), dir_ec);
    }
    auto tmp = index_path;
    tmp += ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (out && out.write(json.data(), static_cast<std::streamsize>(json.size())) && out.flush()) {
      out.close();
      std::filesystem::rename(tmp, index_path, dir_ec);
    }
  }
  return ToJava(env, json);
  } catch (const std::exception& e) {
    return ToJava(env, std::string("{\"ok\":false,\"error\":\"") + JsonEscape(e.what()) + "\"}");
  } catch (...) {
    return ToJava(env, "{\"ok\":false,\"error\":\"RPF inspection failed\"}");
  }
}

}  // extern "C"
