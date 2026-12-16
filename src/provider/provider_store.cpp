// provider_store.cpp - providers.json 读写
#include "provider_store.hpp"

#include <fstream>
#include <sstream>

#include "fs_clock.hpp"
#include "fs_random.hpp"

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace fs {

ProviderStore::ProviderStore(const ghc::filesystem::path& providers_file)
    : file_(providers_file.string()) {
  load();
}

void ProviderStore::load() const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  std::ifstream ifs(file_, std::ios::binary);
  if (!ifs) {
    note_file_state();
    return;
  }
  std::stringstream ss;
  ss << ifs.rdbuf();
  try {
    Json j = Json::parse(ss.str());
    if (j.is_array()) doc_ = j;
  } catch (...) {
    doc_ = Json::array();  // 坏文件：空表起步
  }
  note_file_state();
}

void ProviderStore::note_file_state() const {
  std::error_code ec;
  auto t = ghc::filesystem::last_write_time(file_, ec);
  seen_mtime_ = ec ? 0 : static_cast<int64_t>(t.time_since_epoch().count());
  auto sz = ghc::filesystem::file_size(file_, ec);
  seen_size_ = ec ? 0 : static_cast<uint64_t>(sz);
  last_check_ms_ = WallClock().now_ms();
}

// Pick up another instance's edit.
//
// Two FlashSight processes share ~/.flashsight/providers.json. Each kept its own
// in-memory copy loaded at startup, so editing a provider in one instance left
// the other routing with a stale table - and its next save() OVERWROTE the edit.
// A cross-process lock would fix that, but the user's requirement is explicit:
// "全局配置可以不持锁只监听". So writes stay last-writer-wins (write_atomic
// already publishes atomically) and reads re-stat the file at most every 500 ms.
void ProviderStore::reload_if_changed() const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  int64_t now = WallClock().now_ms();
  if (now - last_check_ms_ < 500) return;
  std::error_code ec;
  auto t = ghc::filesystem::last_write_time(file_, ec);
  int64_t mtime = ec ? 0 : static_cast<int64_t>(t.time_since_epoch().count());
  auto sz = ghc::filesystem::file_size(file_, ec);
  uint64_t size = ec ? 0 : static_cast<uint64_t>(sz);
  last_check_ms_ = now;
  if (mtime == seen_mtime_ && size == seen_size_) return;
  load();
}

bool ProviderStore::save(std::string* err) const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  bool ok = jsonutil::write_atomic(file_, doc_, err);
  if (ok) {
#if !defined(_WIN32)
    ::chmod(file_.c_str(), S_IRUSR | S_IWUSR);  // 600
#endif
  }
  return ok;
}

std::vector<ProviderConn> ProviderStore::list() const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  reload_if_changed();
  std::vector<ProviderConn> out;
  if (!doc_.is_array()) return out;
  for (auto& e : doc_) {
    if (e.is_object()) out.push_back(ProviderConn::from_json(e));
  }
  return out;
}
ProviderConn ProviderStore::get(const std::string& id) const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  reload_if_changed();
  if (!doc_.is_array()) return ProviderConn();
  for (auto& e : doc_) {
    if (e.is_object() && jsonutil::get<std::string>(e, "id", "") == id) {
      return ProviderConn::from_json(e);
    }
  }
  return ProviderConn();
}

std::string ProviderStore::upsert(const ProviderConn& conn) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  if (!doc_.is_array()) doc_ = Json::array();
  ProviderConn c = conn;
  if (c.id.empty()) {
    XorShiftRandom rng(0);
    c.id = "pr_" + rng.hex(4);
  }
  Json cj = c.to_json();
  cj["apiKey"] = c.api_key;  // 显式补回（to_json 不带密钥）
  for (auto& e : doc_) {
    if (e.is_object() && jsonutil::get<std::string>(e, "id", "") == c.id) {
      e = cj;
      return c.id;
    }
  }
  doc_.push_back(cj);
  return c.id;
}

bool ProviderStore::remove(const std::string& id) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  if (!doc_.is_array()) return false;
  for (auto it = doc_.begin(); it != doc_.end(); ++it) {
    if (it->is_object() && jsonutil::get<std::string>(*it, "id", "") == id) {
      doc_.erase(it);
      return true;
    }
  }
  return false;
}

}  // namespace fs