/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__ANDROID__)
#include <android/log.h>
#define LIBERTY_IO_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "HashCityIO", __VA_ARGS__)
#else
#define LIBERTY_IO_LOGI(...) ((void)0)
#endif

#include <rex/assert.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/platform/env.h>
#include <rex/string.h>

#include <dirent.h>
#include <dlfcn.h>
#include <pwd.h>

namespace rex {

std::string path_to_utf8(const std::filesystem::path& path) {
  return path.string();
}

std::u16string path_to_utf16(const std::filesystem::path& path) {
  return rex::string::to_utf16(path.string());
}

std::filesystem::path to_path(const std::string_view source) {
  return source;
}

std::filesystem::path to_path(const std::u16string_view source) {
  return rex::string::to_utf8(source);
}

namespace filesystem {

std::filesystem::path GetExecutablePath() {
#if defined(__ANDROID__)
  // /proc/self/exe is app_process. The runtime and its GPU plugins are shared
  // libraries unpacked side by side into nativeLibraryDir, so report the
  // library holding this code instead.
  Dl_info info{};
  if (dladdr(reinterpret_cast<const void*>(&GetExecutablePath), &info) && info.dli_fname) {
    return info.dli_fname;
  }
#endif
  char buff[FILENAME_MAX] = "";
  const ssize_t n = readlink("/proc/self/exe", buff, FILENAME_MAX - 1);
  buff[n > 0 ? n : 0] = '\0';
  return std::string(buff);
}

std::filesystem::path GetExecutableFolder() {
  return GetExecutablePath().parent_path();
}

#if REX_PLATFORM_ANDROID
// The host supplies real paths; content:// URIs are not resolved on Android.
void AndroidInitialize() {}

void AndroidShutdown() {}

bool IsAndroidContentUri(const std::string_view source) {
  return source.starts_with("content://");
}

int OpenAndroidContentFileDescriptor(const std::string_view uri, const char*) {
  REXLOG_ERROR("content:// URIs are not supported: {}", uri);
  return -1;
}
#endif  // REX_PLATFORM_ANDROID

std::filesystem::path GetUserFolder() {
  // get preferred data home
  if (auto xdg = rex::platform::env::get("XDG_DATA_HOME")) {
    return std::filesystem::path(*xdg);
  }

  // if XDG_DATA_HOME not set, fallback to HOME directory
  if (auto home = rex::platform::env::get("HOME")) {
    return std::filesystem::path(*home) / ".local" / "share";
  }

  // if HOME not set, fall back to passwd entry
  struct passwd pw1 {};
  struct passwd* pw = nullptr;
  char buf[4096];
  if (getpwuid_r(getuid(), &pw1, buf, sizeof(buf), &pw) == 0 && pw && pw->pw_dir) {
    return std::filesystem::path(pw->pw_dir) / ".local" / "share";
  }
  return std::filesystem::path("/tmp");
}

FILE* OpenFile(const std::filesystem::path& path, const std::string_view mode) {
  return fopen(path.c_str(), std::string(mode).c_str());
}

bool Seek(FILE* file, int64_t offset, int origin) {
  return fseeko64(file, off64_t(offset), origin) == 0;
}

int64_t Tell(FILE* file) {
  return int64_t(ftello64(file));
}

bool TruncateStdioFile(FILE* file, uint64_t length) {
  if (fflush(file)) {
    return false;
  }
  int64_t position = Tell(file);
  if (position < 0) {
    return false;
  }
  if (ftruncate64(fileno(file), off64_t(length))) {
    return false;
  }
  if (uint64_t(position) > length) {
    if (!Seek(file, 0, SEEK_END)) {
      return false;
    }
  }
  return true;
}

static uint64_t convertUnixtimeToWinFiletime(time_t unixtime) {
  // Linux uses number of seconds since 1/1/1970, and Windows uses
  // number of nanoseconds since 1/1/1601
  // so we convert linux time to nanoseconds and then add the number of
  // nanoseconds from 1601 to 1970
  // see https://msdn.microsoft.com/en-us/library/ms724228
  uint64_t filetime = (uint64_t(unixtime) * 10000000ULL) + 116444736000000000ULL;
  return filetime;
}

bool CreateEmptyFile(const std::filesystem::path& path) {
  int file = creat(path.c_str(), 0774);
  if (file >= 0) {
    close(file);
    return true;
  }
  return false;
}

bool IsArchivePath(const std::filesystem::path& path) {
  std::string ext = path.extension().string();
  for (char& ch : ext) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return ext == ".img" || ext == ".rpf";
}

uint64_t ComputeFileId(int fd, const std::filesystem::path& path) {
  struct stat st {};
  if (fd >= 0 && fstat(fd, &st) == 0 && st.st_ino != 0) {
    return (static_cast<uint64_t>(st.st_dev) << 40) ^ static_cast<uint64_t>(st.st_ino);
  }
  const std::string s = path.string();
  uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : s) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash ? hash : 1ULL;
}

class ArchiveBlockCache {
 public:
  static constexpr size_t kBlockShift = 18;
  static constexpr size_t kBlockSize = size_t{1} << kBlockShift;  // 256 KiB
  static constexpr size_t kNumShards = 16;

  static ArchiveBlockCache& Instance() {
    static ArchiveBlockCache instance;
    return instance;
  }

  bool Enabled() const noexcept { return max_blocks_per_shard_ > 0; }
  size_t MaxBytes() const noexcept { return max_blocks_per_shard_ * kNumShards * kBlockSize; }

  bool ReadBlock(int fd, uint64_t file_id, uint64_t block_index, void* dst, size_t in_block_offset,
                 size_t bytes_wanted, size_t* out_copied) {
    *out_copied = 0;
    if (!Enabled() || fd < 0 || bytes_wanted == 0 || in_block_offset >= kBlockSize) {
      return false;
    }
    const BlockKey key{file_id, block_index};
    Shard& shard = shards_[ShardIndex(key)];

    {
      std::lock_guard lock(shard.mutex);
      auto it = shard.index.find(key);
      if (it != shard.index.end()) {
        shard.lru.splice(shard.lru.begin(), shard.lru, it->second);
        const Entry& entry = *it->second;
        hits_.fetch_add(1, std::memory_order_relaxed);
        if (in_block_offset < entry.valid_len) {
          const size_t avail = entry.valid_len - in_block_offset;
          const size_t n = std::min(bytes_wanted, avail);
          std::memcpy(dst, entry.data.data() + in_block_offset, n);
          *out_copied = n;
        }
        return true;
      }
    }

    misses_.fetch_add(1, std::memory_order_relaxed);

    std::vector<uint8_t> temp(kBlockSize);
    const size_t aligned_offset = static_cast<size_t>(block_index) << kBlockShift;
    size_t valid_len = 0;
    while (valid_len < kBlockSize) {
      ssize_t got =
          pread(fd, temp.data() + valid_len, kBlockSize - valid_len, aligned_offset + valid_len);
      if (got < 0) {
        if (errno == EINTR) continue;
        if (valid_len == 0) return false;
        break;
      }
      if (got == 0) break;
      valid_len += static_cast<size_t>(got);
    }

    if (in_block_offset < valid_len) {
      const size_t avail = valid_len - in_block_offset;
      const size_t n = std::min(bytes_wanted, avail);
      std::memcpy(dst, temp.data() + in_block_offset, n);
      *out_copied = n;
    }
    if (valid_len == 0) {
      return true;
    }

    std::lock_guard lock(shard.mutex);
    auto existing = shard.index.find(key);
    if (existing != shard.index.end()) {
      shard.lru.splice(shard.lru.begin(), shard.lru, existing->second);
      return true;
    }
    if (shard.lru.size() >= max_blocks_per_shard_) {
      auto last = std::prev(shard.lru.end());
      shard.index.erase(last->key);
      last->key = key;
      last->valid_len = valid_len;
      last->data.swap(temp);
      shard.lru.splice(shard.lru.begin(), shard.lru, last);
      shard.index.emplace(key, last);
    } else {
      Entry entry;
      entry.key = key;
      entry.valid_len = valid_len;
      entry.data = std::move(temp);
      shard.lru.push_front(std::move(entry));
      shard.index.emplace(key, shard.lru.begin());
      resident_bytes_.fetch_add(kBlockSize, std::memory_order_relaxed);
    }
    return true;
  }

  void SeedBlockIfAbsent(int fd, uint64_t file_id, uint64_t block_index) {
    if (!Enabled() || fd < 0) return;
    const BlockKey key{file_id, block_index};
    Shard& shard = shards_[ShardIndex(key)];
    {
      std::lock_guard lock(shard.mutex);
      if (shard.index.find(key) != shard.index.end()) return;
    }
    std::vector<uint8_t> temp(kBlockSize);
    const size_t aligned_offset = static_cast<size_t>(block_index) << kBlockShift;
    size_t valid_len = 0;
    while (valid_len < kBlockSize) {
      ssize_t got =
          pread(fd, temp.data() + valid_len, kBlockSize - valid_len, aligned_offset + valid_len);
      if (got < 0) {
        if (errno == EINTR) continue;
        return;
      }
      if (got == 0) break;
      valid_len += static_cast<size_t>(got);
    }
    if (valid_len == 0) return;
    std::lock_guard lock(shard.mutex);
    if (shard.index.find(key) != shard.index.end()) return;
    if (shard.lru.size() >= max_blocks_per_shard_) {
      auto last = std::prev(shard.lru.end());
      shard.index.erase(last->key);
      last->key = key;
      last->valid_len = valid_len;
      last->data.swap(temp);
      shard.lru.splice(shard.lru.begin(), shard.lru, last);
      shard.index.emplace(key, last);
    } else {
      Entry entry;
      entry.key = key;
      entry.valid_len = valid_len;
      entry.data = std::move(temp);
      shard.lru.push_front(std::move(entry));
      shard.index.emplace(key, shard.lru.begin());
      resident_bytes_.fetch_add(kBlockSize, std::memory_order_relaxed);
    }
  }

  void Trim(int level) {
    if (!Enabled()) return;
    const bool drop_all = (level >= 10);
    const bool drop_half = (!drop_all && level >= 5);
    if (!drop_all && !drop_half) return;
    size_t freed_blocks = 0;
    for (Shard& shard : shards_) {
      std::lock_guard lock(shard.mutex);
      if (drop_all) {
        freed_blocks += shard.lru.size();
        shard.index.clear();
        shard.lru.clear();
      } else {
        const size_t target_keep = shard.lru.size() / 2;
        while (shard.lru.size() > target_keep) {
          auto last = std::prev(shard.lru.end());
          shard.index.erase(last->key);
          shard.lru.pop_back();
          ++freed_blocks;
        }
      }
    }
    const size_t freed_bytes = freed_blocks * kBlockSize;
    uint64_t prev = resident_bytes_.load(std::memory_order_relaxed);
    while (!resident_bytes_.compare_exchange_weak(
        prev, prev > freed_bytes ? prev - freed_bytes : 0, std::memory_order_relaxed)) {
    }
    LIBERTY_IO_LOGI("archive-cache trim level=%d hits=%llu misses=%llu resident=%lluMB", level,
                    static_cast<unsigned long long>(hits_.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(misses_.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(
                        resident_bytes_.load(std::memory_order_relaxed) >> 20));
  }

  void Stats(uint64_t* hits, uint64_t* misses, uint64_t* resident_bytes) const noexcept {
    if (hits) *hits = hits_.load(std::memory_order_relaxed);
    if (misses) *misses = misses_.load(std::memory_order_relaxed);
    if (resident_bytes) *resident_bytes = resident_bytes_.load(std::memory_order_relaxed);
  }

 private:
  struct BlockKey {
    uint64_t file_id;
    uint64_t block_index;
    bool operator==(const BlockKey& o) const noexcept {
      return file_id == o.file_id && block_index == o.block_index;
    }
  };
  struct BlockKeyHash {
    size_t operator()(const BlockKey& k) const noexcept {
      uint64_t x = k.file_id ^ (k.block_index * 0x9e3779b97f4a7c15ULL);
      x ^= x >> 30;
      x *= 0xbf58476d1ce4e5b9ULL;
      x ^= x >> 27;
      return static_cast<size_t>(x);
    }
  };
  struct Entry {
    BlockKey key{};
    size_t valid_len = 0;
    std::vector<uint8_t> data;
  };
  struct Shard {
    std::mutex mutex;
    std::list<Entry> lru;
    std::unordered_map<BlockKey, std::list<Entry>::iterator, BlockKeyHash> index;
  };

  ArchiveBlockCache() {
    size_t budget_mb = 0;
    if (const char* env = std::getenv("LIBERTY_ARCHIVE_CACHE_MB")) {
      budget_mb = static_cast<size_t>(std::max(0L, std::atol(env)));
    } else {
      const long pages = sysconf(_SC_PHYS_PAGES);
      const long page_sz = sysconf(_SC_PAGE_SIZE);
      const uint64_t ram_mb =
          (pages > 0 && page_sz > 0) ? (static_cast<uint64_t>(pages) * page_sz) >> 20 : 6144;
      if (ram_mb >= 10240) {
        budget_mb = 256;
      } else if (ram_mb >= 6000) {
        budget_mb = 128;
      } else {
        budget_mb = 64;
      }
    }
    if (budget_mb > 0) {
      const size_t total_blocks = (budget_mb * size_t{1024} * 1024) / kBlockSize;
      max_blocks_per_shard_ = std::max<size_t>(1, total_blocks / kNumShards);
    }
    LIBERTY_IO_LOGI("archive-cache init budget=%zuMB (%zu blocks/shard x %zu shards)",
                    (max_blocks_per_shard_ * kNumShards * kBlockSize) >> 20,
                    max_blocks_per_shard_, kNumShards);
  }

  static size_t ShardIndex(const BlockKey& k) noexcept {
    return (k.block_index ^ (k.file_id * 17ULL)) & (kNumShards - 1);
  }

  std::array<Shard, kNumShards> shards_{};
  size_t max_blocks_per_shard_ = 0;
  std::atomic<uint64_t> hits_{0};
  std::atomic<uint64_t> misses_{0};
  std::atomic<uint64_t> resident_bytes_{0};
};

std::atomic<bool> g_prewarm_started{false};

void PrewarmSingleFile(const std::filesystem::path& path, size_t max_seed_blocks,
                       size_t max_fadvise_bytes, size_t& seeded_bytes_budget,
                       uint32_t& files_warmed) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) return;
  struct stat st {};
  if (fstat(fd, &st) == 0 && st.st_size > 0) {
    const size_t file_size = static_cast<size_t>(st.st_size);
#if defined(__ANDROID__) || defined(__linux__)
    const size_t fadvise_len =
        max_fadvise_bytes ? std::min(file_size, max_fadvise_bytes) : file_size;
    posix_fadvise(fd, 0, static_cast<off_t>(fadvise_len), POSIX_FADV_WILLNEED);
#endif
    const uint64_t file_id = ComputeFileId(fd, path);
    const size_t total_blocks =
        (file_size + ArchiveBlockCache::kBlockSize - 1) / ArchiveBlockCache::kBlockSize;
    const size_t count = std::min(total_blocks, max_seed_blocks);
    for (size_t b = 0; b < count && seeded_bytes_budget >= ArchiveBlockCache::kBlockSize; ++b) {
      ArchiveBlockCache::Instance().SeedBlockIfAbsent(fd, file_id, b);
      seeded_bytes_budget -= ArchiveBlockCache::kBlockSize;
    }
    ++files_warmed;
  }
  close(fd);
}

void PrewarmDirectoryTree(const std::filesystem::path& dir, size_t max_seed_blocks,
                          size_t max_fadvise_bytes, size_t& seeded_bytes_budget,
                          uint32_t& files_warmed) {
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) return;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(
           dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
    if (ec) break;
    if (!entry.is_regular_file(ec)) continue;
    if (!IsArchivePath(entry.path())) continue;
    PrewarmSingleFile(entry.path(), max_seed_blocks, max_fadvise_bytes, seeded_bytes_budget,
                      files_warmed);
  }
}

class PosixFileHandle : public FileHandle {
 public:
  PosixFileHandle(std::filesystem::path path, int handle, bool read_only)
      : FileHandle(path),
        handle_(handle),
        read_only_(read_only),
        use_block_cache_(read_only && IsArchivePath(path) &&
                         ArchiveBlockCache::Instance().Enabled()),
        file_id_(use_block_cache_ ? ComputeFileId(handle, path) : 0) {}
  ~PosixFileHandle() override {
    close(handle_);
    handle_ = -1;
  }
  bool Read(size_t file_offset, void* buffer, size_t buffer_length,
            size_t* out_bytes_read) override {
    if (use_block_cache_ && buffer_length > 0 && buffer_length <= (4u << 20)) {
      auto& cache = ArchiveBlockCache::Instance();
      uint8_t* dst = static_cast<uint8_t*>(buffer);
      size_t total_read = 0;
      size_t cur_offset = file_offset;
      while (total_read < buffer_length) {
        const uint64_t block_idx = cur_offset >> ArchiveBlockCache::kBlockShift;
        const size_t in_block = cur_offset & (ArchiveBlockCache::kBlockSize - 1);
        const size_t want = std::min(buffer_length - total_read,
                                     ArchiveBlockCache::kBlockSize - in_block);
        size_t copied = 0;
        if (!cache.ReadBlock(handle_, file_id_, block_idx, dst + total_read, in_block, want,
                             &copied)) {
          if (total_read == 0) {
            *out_bytes_read = 0;
            return false;
          }
          break;
        }
        total_read += copied;
        cur_offset += copied;
        if (copied < want) break;
      }
      *out_bytes_read = total_read;
      return true;
    }
    if (read_only_ && buffer_length > 0 && buffer_length <= 32768) {
      std::lock_guard lock(cache_mutex_);
      if (file_offset >= cache_offset_ && buffer_length <= cache_len_ &&
          file_offset - cache_offset_ <= cache_len_ - buffer_length) {
        std::memcpy(buffer, cache_.data() + (file_offset - cache_offset_), buffer_length);
        *out_bytes_read = buffer_length;
        return true;
      }
      constexpr size_t kReadAheadBytes = 131072;
      if (cache_.size() != kReadAheadBytes) {
        cache_.resize(kReadAheadBytes);
      }
      const size_t aligned_offset = file_offset & ~size_t(4095);
      ssize_t got;
      do {
        got = pread(handle_, cache_.data(), kReadAheadBytes, aligned_offset);
      } while (got < 0 && errno == EINTR);
      if (got > 0) {
        cache_offset_ = aligned_offset;
        cache_len_ = size_t(got);
        if (file_offset >= cache_offset_ && file_offset - cache_offset_ < cache_len_) {
          const size_t avail = cache_len_ - (file_offset - cache_offset_);
          const size_t copy_bytes = buffer_length < avail ? buffer_length : avail;
          std::memcpy(buffer, cache_.data() + (file_offset - cache_offset_), copy_bytes);
          *out_bytes_read = copy_bytes;
          return true;
        }
      } else {
        cache_len_ = 0;
      }
    }
    ssize_t out;
    do {
      out = pread(handle_, buffer, buffer_length, file_offset);
    } while (out < 0 && errno == EINTR);
    *out_bytes_read = out < 0 ? 0 : static_cast<size_t>(out);
    return out >= 0 ? true : false;
  }
  bool Write(size_t file_offset, const void* buffer, size_t buffer_length,
             size_t* out_bytes_written) override {
    {
      std::lock_guard lock(cache_mutex_);
      cache_len_ = 0;
    }
    ssize_t out = pwrite(handle_, buffer, buffer_length, file_offset);
    *out_bytes_written = out < 0 ? 0 : static_cast<size_t>(out);
    return out >= 0 ? true : false;
  }
  bool SetLength(size_t length) override {
    {
      std::lock_guard lock(cache_mutex_);
      cache_len_ = 0;
    }
    return ftruncate(handle_, length) >= 0 ? true : false;
  }
  void Flush() override { fsync(handle_); }

 private:
  int handle_ = -1;
  bool read_only_ = false;
  bool use_block_cache_ = false;
  uint64_t file_id_ = 0;
  std::mutex cache_mutex_;
  std::vector<uint8_t> cache_;
  size_t cache_offset_ = 0;
  size_t cache_len_ = 0;
};

std::unique_ptr<FileHandle> FileHandle::OpenExisting(const std::filesystem::path& path,
                                                     uint32_t desired_access,
                                                     bool /*allow_share_delete*/) {
  // POSIX allows unlinking/replacing an open file, so there is no share-delete
  // analog to thread through here.
  const bool wants_read =
      (desired_access & (FileAccess::kGenericRead | FileAccess::kGenericExecute |
                         FileAccess::kGenericAll | FileAccess::kFileReadData)) != 0;
  const bool wants_write =
      (desired_access & (FileAccess::kGenericWrite | FileAccess::kGenericAll |
                         FileAccess::kFileWriteData | FileAccess::kFileAppendData)) != 0;
  int open_access = wants_write ? (wants_read ? O_RDWR : O_WRONLY) : O_RDONLY;
  if (desired_access & FileAccess::kFileAppendData) {
    open_access |= O_APPEND;
  }
  int handle = open(path.c_str(), open_access);
  if (handle == -1) {
    // TODO(benvanik): pick correct response.
    return nullptr;
  }
  const bool read_only = (open_access & O_ACCMODE) == O_RDONLY;
  return std::make_unique<PosixFileHandle>(path, handle, read_only);
}

bool GetInfo(const std::filesystem::path& path, FileInfo* out_info) {
  struct stat st;
  if (stat(path.c_str(), &st) == 0) {
    if (S_ISDIR(st.st_mode)) {
      out_info->type = FileInfo::Type::kDirectory;
      out_info->total_size = 0;
    } else {
      out_info->type = FileInfo::Type::kFile;
      out_info->total_size = st.st_size;
    }
    out_info->path = path.parent_path();
    out_info->name = path.filename();
    out_info->create_timestamp = convertUnixtimeToWinFiletime(st.st_ctime);
    out_info->access_timestamp = convertUnixtimeToWinFiletime(st.st_atime);
    out_info->write_timestamp = convertUnixtimeToWinFiletime(st.st_mtime);
    return true;
  }
  return false;
}

std::vector<FileInfo> ListFiles(const std::filesystem::path& path) {
  std::vector<FileInfo> result;

  DIR* dir = opendir(path.c_str());
  if (!dir) {
    return result;
  }

  while (auto ent = readdir(dir)) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
      continue;
    }

    FileInfo info;

    info.name = ent->d_name;
    struct stat st {};
    if (stat((path / info.name).c_str(), &st) != 0) {
      continue;
    }
    info.create_timestamp = convertUnixtimeToWinFiletime(st.st_ctime);
    info.access_timestamp = convertUnixtimeToWinFiletime(st.st_atime);
    info.write_timestamp = convertUnixtimeToWinFiletime(st.st_mtime);
    info.path = path;
    if (S_ISDIR(st.st_mode)) {
      info.type = FileInfo::Type::kDirectory;
      info.total_size = 0;
    } else {
      info.type = FileInfo::Type::kFile;
      info.total_size = st.st_size;
    }
    result.push_back(info);
  }
  closedir(dir);
  return result;
}

}  // namespace filesystem
}  // namespace rex

extern "C" __attribute__((visibility("default"), used)) void liberty_android_trim_archive_cache(
    int level) {
  rex::filesystem::ArchiveBlockCache::Instance().Trim(level);
}

extern "C" __attribute__((visibility("default"), used)) void liberty_android_get_archive_cache_stats(
    uint64_t* hits, uint64_t* misses, uint64_t* resident_bytes) {
  rex::filesystem::ArchiveBlockCache::Instance().Stats(hits, misses, resident_bytes);
}

extern "C" __attribute__((visibility("default"), used)) void liberty_android_start_map_prewarm(
    const char* game_root) {
  auto& cache = rex::filesystem::ArchiveBlockCache::Instance();
  if (!cache.Enabled() || !game_root || !game_root[0]) return;
  if (rex::filesystem::g_prewarm_started.exchange(true, std::memory_order_acq_rel)) return;
  std::string root(game_root);
  std::thread([root]() {
    setpriority(PRIO_PROCESS, 0, 10);
    const auto t0 = std::chrono::steady_clock::now();
    size_t budget = std::min<size_t>(
        size_t{32} << 20, rex::filesystem::ArchiveBlockCache::Instance().MaxBytes() / 4);
    const size_t initial_budget = budget;
    uint32_t files = 0;
    const std::filesystem::path base(root);
    const std::filesystem::path xbox = base / "xbox360";
    // Hot small metadata, generic/props & resident archives first (up to 1 MB each).
    rex::filesystem::PrewarmSingleFile(base / "xbox360.rpf", 4, 0, budget, files);
    rex::filesystem::PrewarmSingleFile(base / "common.rpf", 4, 0, budget, files);
    rex::filesystem::PrewarmDirectoryTree(xbox / "data" / "maps" / "generic", 4, 0, budget, files);
    rex::filesystem::PrewarmDirectoryTree(xbox / "data" / "maps" / "props", 4, 0, budget, files);
    rex::filesystem::PrewarmDirectoryTree(xbox / "textures", 4, 0, budget, files);
    // Pre-seed IMG headers & TOCs (first 512 KB) + page-cache hint first 4 MB for main boroughs.
    rex::filesystem::PrewarmDirectoryTree(xbox / "data" / "maps" / "east", 2, 4u << 20, budget,
                                          files);
    rex::filesystem::PrewarmDirectoryTree(xbox / "data" / "maps" / "manhat", 2, 4u << 20, budget,
                                          files);
    rex::filesystem::PrewarmDirectoryTree(xbox / "data" / "maps" / "jersey", 2, 4u << 20, budget,
                                          files);
    rex::filesystem::PrewarmDirectoryTree(xbox / "data" / "maps" / "interiors", 2, 4u << 20,
                                          budget, files);
    rex::filesystem::PrewarmDirectoryTree(xbox / "models", 2, 4u << 20, budget, files);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    LIBERTY_IO_LOGI("map-prewarm: files=%u preseeded=%lluKB ms=%lld", files,
                    static_cast<unsigned long long>((initial_budget - budget) >> 10),
                    static_cast<long long>(ms));
  }).detach();
}
