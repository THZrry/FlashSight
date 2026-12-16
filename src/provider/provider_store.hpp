// provider_store.hpp - providers.json 读写 + 密钥管理（provider.md §2；600 权限；TODO 钥匙串）
#pragma once
#include <mutex>
#include <string>
#include <vector>

#include <ghc/filesystem.hpp>

#include "fs_error.hpp"
#include "fs_json.hpp"
#include "provider_types.hpp"

namespace fs {

// 连接增删改查（FsApi: provider.listProviders / testConnection）
class ProviderStore {
 public:
  explicit ProviderStore(const ghc::filesystem::path& providers_file);

  // 载入 providers.json（坏文件宽容：空表起步）
  void load() const;
  // Re-read the file if another instance changed it. Called by the READ paths
  // (list/get) with a short TTL, so several FlashSight instances see each
  // other's edits without any cross-process lock: "全局配置可以不持锁只监听".
  // Writes still go through save() -> write_atomic (pid-tagged temp + rename),
  // which is enough for last-writer-wins on a settings file.
  void reload_if_changed() const;
  // 原子持久化（含密钥，前期明文；POSIX 下尝试 chmod 600）
  bool save(std::string* err) const;

  // 增删改查（改走 upsert：读 → 改 → upsert → save）
  std::vector<ProviderConn> list() const;
  // 按 id 查找（未找到返回空值：id 为空）
  ProviderConn get(const std::string& id) const;
  // upsert（id 为空则生成）；返回最终 id
  std::string upsert(const ProviderConn& conn);
  bool remove(const std::string& id);

  // 落盘路径（暴露给 UI/诊断）
  const std::string& file_path() const { return file_; }

 private:
  // 递归锁：list/get 调 reload_if_changed -> load，公开方法会互相调用。
  // 保护 doc_、seen_mtime_、seen_size_、last_check_ms_。
  mutable std::recursive_mutex mu_;
  std::string file_;
  // `mutable`: reload_if_changed() is const (it is called from list()/get()) and
  // refreshes this from disk. A read path may refresh a cache; it does not
  // change the object's logical value.
  mutable Json doc_ = Json::array();  // [ {conn...}, ... ]
  // mtime/size of the file when doc_ was read. A change means another instance
  // wrote it; reload_if_changed() picks that up.
  mutable int64_t seen_mtime_ = 0;
  mutable uint64_t seen_size_ = 0;
  mutable int64_t last_check_ms_ = 0;
  void note_file_state() const;
};

}  // namespace fs