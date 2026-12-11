// fs_json.cpp - atomic json write (write tmp then rename; never leaves half file)
#include "fs_json.hpp"

#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>

#include <ghc/filesystem.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fs {
namespace jsonutil {

// 原子写 JSON：先写临时文件再 rename（写坏不残留半截文件）
//
// The temp name carries the pid AND a counter, because TWO FlashSight instances
// share one data root (~/.flashsight) and therefore the same target paths. A
// fixed `<path>.tmp` meant both processes wrote the same temp file: one would
// rename it away while the other was still writing, and the loser's rename then
// found nothing (or, with the remove-and-retry path below, DELETED the good file
// the winner had just published). That is what made config.json / providers.json
// vanish mid-session in the other instance - an empty provider list, then a
// request routed to the wrong connection, then a reply that "cut off mid-thought".
std::string unique_tmp_name(const std::string& path) {
  static std::atomic<uint64_t> counter{0};
  const uint64_t n = counter.fetch_add(1) + 1;
  const uint64_t pid =
#ifdef _WIN32
      static_cast<uint64_t>(GetCurrentProcessId());
#else
      static_cast<uint64_t>(getpid());
#endif
  return path + ".tmp" + std::to_string(pid) + "-" + std::to_string(n);
}

bool write_atomic(const std::string& path, const Json& j, std::string* err) {
  ghc::filesystem::path p(path);
  try {
    ghc::filesystem::path parent = p.parent_path();
    if (!parent.empty() && !ghc::filesystem::exists(parent)) {
      ghc::filesystem::create_directories(parent);
    }
    std::string tmp = unique_tmp_name(p.string());
    {
      std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
      if (!ofs) {
        if (err) *err = "cannot open temp file: " + tmp;
        return false;
      }
      ofs << dump_safe(j, 2);
      ofs.flush();
      if (!ofs) {
        if (err) *err = "write failed: " + tmp;
        return false;
      }
    }
    std::error_code ec;
    // Retry a few times: on Windows a concurrent reader can hold the target open
    // for a moment, and rename-over-existing then fails with a sharing violation.
    // NEVER remove the target to make room - that is what lost the file.
    for (int attempt = 0; attempt < 20; ++attempt) {
      ghc::filesystem::rename(tmp, path, ec);
      if (!ec) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      ec.clear();
    }
    if (err) *err = "rename failed: " + ec.message();
    ghc::filesystem::remove(tmp, ec);
    return false;
  } catch (const std::exception& e) {
    if (err) *err = std::string("json write error: ") + e.what();
    return false;
  }
}

}  // namespace jsonutil
}  // namespace fs