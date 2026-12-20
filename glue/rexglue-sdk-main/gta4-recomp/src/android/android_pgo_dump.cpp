// Profile-guided optimization, recording build only (LIBERTY_ANDROID_PGO=generate).
// Android never runs atexit for an app process, so the counters are written
// from a background thread every 30s; each write replaces the file with
// the cumulative counters of this process. Pull the .profraw files from
// $HOME/pgo (e.g. /sdcard/gtaiv/pgo) and merge them with llvm-profdata.
#if defined(LIBERTY_PGO_GENERATE)

#include <android/log.h>
#include <sys/stat.h>

#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>

extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_set_filename(const char*);

namespace {

struct PgoDumper {
  PgoDumper() {
    const char* home = std::getenv("HOME");
    std::string dir = (home && home[0]) ? std::string(home) + "/pgo" : "/sdcard/gtaiv/pgo";
    mkdir(dir.c_str(), 0775);
    static const auto* kPattern = new std::string(dir + "/libmain-%p.profraw");
    __llvm_profile_set_filename(kPattern->c_str());
    std::thread([] {
      for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(30));
        const int result = __llvm_profile_write_file();
        __android_log_print(ANDROID_LOG_WARN, "HashCity", "pgo: libmain written (%d) to %s",
                            result, kPattern->c_str());
      }
    }).detach();
  }
};

PgoDumper pgo_dumper;

}  // namespace

#endif
