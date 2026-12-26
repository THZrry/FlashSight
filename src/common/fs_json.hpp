// fs_json.hpp - JSON helpers (nlohmann/json)
#pragma once

#include <string>
#include <type_traits>
// The vendored dependency is nlohmann's single header at
// 3rdparty/json/json.hpp (scripts/fetch_3rdparty.py). Do not include
// "nlohmann/json.hpp": that path only existed on machines where someone had
// created a shim by hand, so a clean checkout failed with "nlohmann/json.hpp:
// No such file or directory".
#include "json.hpp"

namespace fs {

// ORDER-PRESERVING JSON.
//
// `nlohmann::json` stores object members in a `std::map`, so `dump()` emits keys
// in ALPHABETICAL order rather than the order they were written. That is not a
// cosmetic detail here: the tool schemas in this file are written as
// `{start, end, newText}` and were serialised as `end, newText, start`, and the
// model then repeated the fields in that order when it called the tool. The user
// spotted exactly that ("edit_file 的参数顺序居然是 end, content, start").
//
// `ordered_json` is the same library with a vector-backed object container, so a
// key keeps its insertion position. It is a plain `basic_json<>` specialisation
// (nlohmann 3.11.3, src line 3431) and works on C++11, so the c++14 build is
// unaffected.
using Json = nlohmann::ordered_json;

namespace jsonutil {

// ---- parsing without exceptions -------------------------------------------
//
// nlohmann's Json::parse() throws parse_error on malformed input. Under emcc the
// compiler is invoked with -fignore-exceptions, which DELETES every try/catch
// body: a `try { Json::parse(x) } catch (...)` guard is compiled away entirely,
// so the throw goes straight through the wasm boundary into the JS caller. That
// is how one provider chunk with a trailing newline produced
// "FlashSight startup error: C++ exception" over a working UI.
//
// parse() therefore never throws: it asks nlohmann for the no-exception path
// (allow_exceptions = false), which returns a discarded value instead, and
// reports that as `false`. Callers get a bool, exactly like the try/catch they
// used to write, and nothing crosses the wasm boundary.
inline bool parse(const std::string& text, Json* out) {
  if (!out) return false;
  Json j = Json::parse(text, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded()) return false;
  *out = std::move(j);
  return true;
}

// The common "parse or fall back" shape: a detail/args blob that may be empty,
// truncated or not JSON at all. Returns `fallback` when it cannot be parsed.
inline Json parse_or(const std::string& text, const Json& fallback = Json()) {
  Json j;
  if (!parse(text, &j)) return fallback;
  return j;
}

// ---- value access without exceptions --------------------------------------
//
// `it->get<T>()` throws type_error when the stored type does not match. With
// -fignore-exceptions the catch is gone, so the throw escapes. The accessor
// type-checks FIRST and converts only when the check passed: there is no throw
// to catch, so nothing depends on the exception mechanism.
template <typename T>
T value_or(const Json& v, const T& def) {
  if (std::is_same<T, std::string>::value && !v.is_string()) return def;
  if (std::is_same<T, bool>::value && !v.is_boolean()) return def;
  // `bool` IS arithmetic in the type traits, and a JSON bool is NOT a number -
  // without the !is_same<bool> guard the bool case fell through to the number
  // check and every get<bool> returned its default.
  if (std::is_arithmetic<T>::value && !std::is_same<T, bool>::value &&
      !v.is_number()) {
    return def;
  }
  // T == Json is the identity conversion and cannot throw; every other T is
  // guarded above.
  return v.get<T>();
}

// 安全取值：key 缺失或类型不符返回缺省
template <typename T>
T get(const Json& j, const std::string& key, const T& def) {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || it->is_null()) return def;
  return value_or<T>(*it, def);
}

// 安全取值：int64 自动转换
inline int64_t get_int(const Json& j, const std::string& key, int64_t def) {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || it->is_null()) return def;
  if (it->is_number()) return it->get<int64_t>();
  return def;
}

// 安全取值：double
inline double get_number(const Json& j, const std::string& key, double def) {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end() || it->is_null()) return def;
  if (it->is_number()) return it->get<double>();
  return def;
}

}  // namespace jsonutil

// Serialize JSON without ever throwing on bad bytes.
//
// nlohmann::json::dump() throws type_error.316 the moment a string holds invalid
// UTF-8 - and a tool result, a terminal line or a model delta CAN hold exactly
// that (a GBK file read before decoding existed, a terminal writing CP936, a
// broken provider chunk). An exception thrown while building a message unwound
// the whole turn and nothing was persisted, so every dump of untrusted content
// goes through here. Invalid sequences become U+FFFD instead of losing the turn.
inline std::string dump_safe(const Json& j, int indent = -1) {
  return j.dump(indent, ' ', false, Json::error_handler_t::replace);
}

// 原子写 JSON：先写临时文件再 rename（写坏不残留半截文件），实现见 fs_json.cpp
namespace jsonutil {
bool write_atomic(const std::string& path, const Json& j, std::string* err);
// 临时文件名：带 pid + 进程内序号。两个 FlashSight 实例共用同一个数据根目录，
// 固定的 `<path>.tmp` 会被两边抢写（一方 rename 走了另一方还在写）。非 JSON 的
// 原子写（会话 mark_seen、规划文档）也要用它。
std::string unique_tmp_name(const std::string& path);
}  // namespace jsonutil

}  // namespace fs