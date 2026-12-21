// file_tools.cpp - read_file / list_dir / find_files / write_file / edit_file / remove_file
//
// EDIT PROTOCOL (hash + line numbers)
// -----------------------------------
// The model reads a file, gets `hash` and per-line numbers, then edits by line
// range. Every edit may carry the hash it read AND the exact text it expects on
// those lines, so two independent checks catch the two ways an edit goes wrong:
//
//   * hash mismatch  -> the file changed since the read (concurrent save,
//                       formatter, another agent). The edit is refused and the
//                       model gets the CURRENT hash + a hint to re-read.
//   * expect mismatch -> the line numbers are right but the content is not what
//                       the model thinks it is (stale read, off-by-one). The
//                       actual text is returned so the model can correct itself
//                       instead of guessing.
//
// Both failures are reported as data, never as a silent partial write: a
// wrong edit that "succeeds" is the most expensive bug in a coding agent.
#include "file_tools.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>

#include <ghc/filesystem.hpp>

#include "fs_hash.hpp"
#include "fs_path.hpp"
#include "fs_utf8.hpp"
#include "file_lock.hpp"
#include "noise_detect.hpp"
#include "storage/fs_patch.hpp"

namespace fs {

namespace {

// Read guards. A coding agent that reads a 200 MB log into memory stalls the
// whole session; one that silently truncates makes the model reason about a
// file it cannot see. Refuse, and say exactly what to do instead.
constexpr int64_t kHardMaxBytes = 32LL * 1024 * 1024;   // absolute refusal
constexpr int64_t kSoftMaxBytes = 1024LL * 1024;        // needs explicit paging
constexpr size_t kMaxLineChars = 4000;                  // per-line output cap

// Reject misspelled/renamed fields instead of silently accepting them. The
// model once sent {count, ranges:[{end,newBytes,start}]} to edit_file; the old
// handler ignored all of it and applied nothing, then the model believed it had
// edited the file. That is worse than a hard error.
bool only_keys(const Json& obj, std::initializer_list<const char*> allowed,
               std::string* bad) {
  if (!obj.is_object()) {
    if (bad) *bad = "expected an object";
    return false;
  }
  for (Json::const_iterator it = obj.begin(); it != obj.end(); ++it) {
    bool ok = false;
    for (const char* k : allowed) {
      if (it.key() == k) {
        ok = true;
        break;
      }
    }
    if (!ok) {
      if (bad) *bad = "unknown field: " + it.key();
      return false;
    }
  }
  return true;
}

// edit_file has existed in more than one shape, and a long session's stored tool
// calls teach the model the old spelling (end/newText/start, flat startLine/text/
// endLine). Accept those KNOWN aliases and normalise to
// {path,hash,edits:[{start,end,newText}]}; unknown fields are still rejected.
bool pick_edit_int(const Json& e, std::initializer_list<const char*> keys, int* out) {
  for (const char* k : keys) {
    if (!e.contains(k)) continue;
    if (!e[k].is_number()) continue;
    *out = static_cast<int>(e[k].get<int64_t>());
    return true;
  }
  return false;
}
bool pick_edit_text(const Json& e, std::initializer_list<const char*> keys,
                    std::string* out) {
  for (const char* k : keys) {
    if (!e.contains(k)) continue;
    if (!e[k].is_string()) continue;
    *out = e[k].get<std::string>();
    return true;
  }
  return false;
}
// Line count of a replacement snippet. A trailing newline is a terminator, not
// an extra empty line (the caller writes "a\nb\n" for two lines).
int snippet_lines(const std::string& s) {
  if (s.empty()) return 0;
  int n = 1;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\n') ++n;
  }
  if (s[s.size() - 1] == '\n') --n;
  return n < 1 ? 1 : n;
}

// TWO ACCEPTED SHAPES for one edit:
//
//   {start, end, newText}      - replace lines [start, end] with newText
//   {start, replaced, content} - replace the text `replaced` (which the caller
//                                says starts at `start`) with `content`
//
// The second one is what the model actually knows: it has the text in front of
// it, not the line count. It is also SAFER: `replaced` is checked against the
// file, so a stale line number is caught here instead of silently replacing the
// wrong lines - which is the failure this tool kept producing. Pass `replaced`
// as "" (or omit it) to insert without deleting.
Json normalize_edit_file_args(const Json& args) {
  Json out = args;
  auto norm_one = [](const Json& e) -> Json {
    if (!e.is_object()) return e;
    int start = 0, end = 0;
    std::string text, replaced;
    bool have_start = pick_edit_int(e, {"start", "startLine", "startline", "start_line"}, &start);
    bool have_end = pick_edit_int(e, {"end", "endLine", "endline", "end_line"}, &end);
    bool have_text = pick_edit_text(e, {"newText", "text", "new_text", "content"}, &text);
    bool have_replaced =
        pick_edit_text(e, {"replaced", "oldText", "old_text", "expect"}, &replaced);
    Json n = Json::object();
    if (have_start) n["start"] = start;
    if (have_replaced) {
      // `replaced` fixes the range: it starts at `start` and spans as many lines
      // as the snippet has. An explicit `end` must agree with it.
      n["expect"] = replaced;
      if (!have_end) end = start + snippet_lines(replaced) - 1;
    }
    // `replaced` derives the end line, so the object form must carry it too;
    // the validator below requires both start and end.
    if (have_end || (have_start && have_replaced)) n["end"] = end;
    if (have_text) n["newText"] = text;
    // Preserve nothing else: an unknown source key must still be rejected.
    return n;
  };
  if (out.contains("edits") && out["edits"].is_array()) {
    Json norm = Json::array();
    for (auto& e : out["edits"]) norm.push_back(norm_one(e));
    out["edits"] = norm;
    return out;
  }
  // Flat single edit: {path, hash, start, end, newText} or {start, replaced,
  // content} (or their aliases).
  int start = 0, end = 0;
  std::string text, replaced;
  bool have_start = pick_edit_int(out, {"start", "startLine", "startline", "start_line"}, &start);
  bool have_text = pick_edit_text(out, {"newText", "text", "new_text", "content"}, &text);
  bool have_replaced =
      pick_edit_text(out, {"replaced", "oldText", "old_text", "expect"}, &replaced);
  bool have_end = pick_edit_int(out, {"end", "endLine", "endline", "end_line"}, &end);
  if (have_start && have_text && (have_end || have_replaced)) {
    if (have_replaced && !have_end) end = start + snippet_lines(replaced) - 1;
    Json e = Json{{"start", start}, {"end", end}, {"newText", text}};
    if (have_replaced) e["expect"] = replaced;
    // Remove every alias from the top level so only_keys does not reject them.
    const char* drop[] = {"start", "startLine", "startline", "start_line",
                          "end", "endLine", "endline", "end_line",
                          "newText", "text", "new_text", "content",
                          "replaced", "oldText", "old_text", "expect"};
    for (const char* k : drop) out.erase(k);
    out["edits"] = Json::array({e});
  }
  return out;
}

// Cheap balance warnings for inserted text. A range replacement can be a partial
// snippet, so these are warnings, never a refusal. They catch the exact failure
// the user hit twice: an inserted block was missing a closing brace / comment
// terminator and the file stopped compiling.
std::vector<std::string> balance_warnings(const std::string& s) {
  std::vector<std::string> out;
  int brace = 0, paren = 0;
  bool block_comment = false;
  bool in_str = false, in_line = false;
  char quote = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i], n = i + 1 < s.size() ? s[i + 1] : '\0';
    if (in_line) {
      if (c == '\n') in_line = false;
      continue;
    }
    if (block_comment) {
      if (c == '*' && n == '/') { block_comment = false; ++i; }
      continue;
    }
    if (in_str) {
      if (c == '\\') { ++i; continue; }
      if (c == quote) in_str = false;
      continue;
    }
    if (c == '/' && n == '/') { in_line = true; ++i; continue; }
    if (c == '/' && n == '*') { block_comment = true; ++i; continue; }
    if (c == '"' || c == '\'') { in_str = true; quote = c; continue; }
    if (c == '{') ++brace;
    if (c == '}') --brace;
    if (c == '(') ++paren;
    if (c == ')') --paren;
  }
  if (block_comment) out.push_back("newText ends inside an unterminated /* comment");
  if (in_str) out.push_back("newText ends inside an unterminated string");
  if (brace != 0) out.push_back("newText has unbalanced braces (delta " +
                                std::to_string(brace) + ")");
  if (paren != 0) out.push_back("newText has unbalanced parentheses (delta " +
                                std::to_string(paren) + ")");
  return out;
}

// Last successful edit/write content, for a one-step undo. Scoped to the
// process and keyed by canonical path; a failed write never replaces it.
struct UndoSnapshot {
  std::string before;
  bool valid = false;
};
std::mutex& undo_mu() {
  static std::mutex m;
  return m;
}
std::map<std::string, UndoSnapshot>& undo_map() {
  static std::map<std::string, UndoSnapshot> m;
  return m;
}
void remember_undo(const ghc::filesystem::path& p, const std::string& before) {
  if (before.size() > static_cast<size_t>(kHardMaxBytes)) return;
  std::lock_guard<std::mutex> lk(undo_mu());
  UndoSnapshot s;
  s.before = before;
  s.valid = true;
  undo_map()[p.lexically_normal().string()] = std::move(s);
}

// 二进制守卫：前 4KB 含 NUL 即判二进制
bool is_binary(const std::string& content) {
  size_t n = std::min(content.size(), size_t(4096));
  for (size_t i = 0; i < n; ++i) {
    if (content[i] == '\0') return true;
  }
  return false;
}

// Why a read failed. "Missing" and "too large" need DIFFERENT answers: a model
// told "not found" about a 2 GB file hunts for a file that is right there.
enum class ReadStatus { kOk, kMissing, kTooLarge };

// Read a whole file, bounded. Every caller here loads the file ENTIRELY into
// memory (then maybe decodes a copy of it), and `edit_file` used to do that with
// NO size check at all: one model path pointing at a build artifact was enough
// to move the machine into swap - the app and the desktop froze together. A
// peek at the first bytes is read_file's job, with paging; this one refuses.
ReadStatus read_text_file(const ghc::filesystem::path& p, std::string* out,
                          int64_t max_bytes = kHardMaxBytes) {
  std::error_code ec;
  if (!ghc::filesystem::exists(p, ec)) return ReadStatus::kMissing;
  auto sz = ghc::filesystem::file_size(p, ec);
  if (!ec && static_cast<int64_t>(sz) > max_bytes) return ReadStatus::kTooLarge;
  std::ifstream ifs(p.string(), std::ios::binary);
  if (!ifs) return ReadStatus::kMissing;
  std::stringstream ss;
  ss << ifs.rdbuf();
  *out = ss.str();
  return ReadStatus::kOk;
}

bool write_text_file(const ghc::filesystem::path& p, const std::string& content) {
  if (!p.parent_path().empty() && !ghc::filesystem::exists(p.parent_path())) {
    ghc::filesystem::create_directories(p.parent_path());
  }
  std::ofstream ofs(p.string(), std::ios::binary | std::ios::trunc);
  if (!ofs) return false;
  ofs << content;
  ofs.flush();
  return !!ofs;
}

// A file split into lines, keeping everything needed to write it back BYTE
// IDENTICALLY except for the edited range.
//
// The trailing newline is the subtle part: "a\nb\n" is two lines, and dropping
// the final "\n" on save would (a) violate the POSIX text-file convention and
// (b) make every diff show the last line as changed. It is therefore tracked
// explicitly instead of being lost in the split.
struct TextFile {
  std::vector<std::string> lines;
  std::string eol = "\n";
  bool final_newline = false;
};

TextFile split_text(const std::string& content) {
  TextFile tf;
  tf.eol = content.find("\r\n") != std::string::npos ? "\r\n" : "\n";
  tf.final_newline = !content.empty() && content.back() == '\n';
  std::string cur;
  for (size_t i = 0; i < content.size(); ++i) {
    char c = content[i];
    if (c == '\r' && i + 1 < content.size() && content[i + 1] == '\n') continue;
    if (c == '\n') {
      tf.lines.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  // A trailing newline already closed the last line; anything left is a real
  // (unterminated) final line.
  if (!cur.empty()) tf.lines.push_back(cur);
  return tf;
}

std::string join_text(const std::vector<std::string>& lines, const std::string& eol,
                      bool final_newline) {
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i) out += eol;
    out += lines[i];
  }
  if (final_newline && !lines.empty()) out += eol;
  return out;
}

// Rewrite line endings. "lf" is the DEFAULT now: CRLF is the source of a whole
// class of editor/agent mismatches (the model's `expect` and `newText` use \n,
// the file may be \r\n), and a repo that really wants CRLF can pass "crlf" or
// keep its files untouched with "preserve".
std::string apply_eol(const std::string& text, const std::string& mode,
                      const std::string& fallback_eol) {
  if (mode.empty() || mode == "preserve") return text;
  std::string want = mode == "crlf" ? "\r\n" : "\n";
  std::string out;
  out.reserve(text.size() + text.size() / 16);
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c == '\r') {
      if (i + 1 < text.size() && text[i + 1] == '\n') continue;  // handled by \n
      out += want;  // lone CR: normalise it
      continue;
    }
    if (c == '\n') {
      out += want;
      continue;
    }
    out.push_back(c);
  }
  (void)fallback_eol;
  return out;
}

// 规范化项目内路径（防止 .. 逃逸）
ghc::filesystem::path resolve_in(const std::string& cwd, const std::string& rel) {
  ghc::filesystem::path base = pathutil::normalize(cwd);
  ghc::filesystem::path p = pathutil::normalize(base / rel);
  if (!pathutil::is_within(p, base) && p != base) {
    return ghc::filesystem::path();
  }
  return p;
}

// full 权限下解析路径：允许项目外（绝对或相对）
ghc::filesystem::path resolve_any(const std::string& cwd, const std::string& rel) {
  ghc::filesystem::path raw(rel);
  if (raw.is_absolute()) return pathutil::normalize(raw);
  return pathutil::normalize(pathutil::normalize(cwd) / rel);
}

bool escapes_project(const std::string& cwd, const std::string& rel) {
  ghc::filesystem::path base = pathutil::normalize(cwd);
  if (base.empty()) return false;
  ghc::filesystem::path raw(rel);
  ghc::filesystem::path p = raw.is_absolute()
                                ? pathutil::normalize(raw)
                                : pathutil::normalize(base / rel);
  return !pathutil::is_within(p, base) && p != base;
}

ghc::filesystem::path resolve_by_perm(const ToolContext& ctx, const std::string& rel) {
  if (ctx.permission == "full" || ctx.approved) return resolve_any(ctx.cwd, rel);
  return resolve_in(ctx.cwd, rel);
}

// 写权限门（addon2 A4 + permissions.md）
FsResult check_write_perm(const ToolContext& ctx, const ghc::filesystem::path& p,
                          const std::string& rel) {
  if (ctx.deny_check) {
    std::string reason;
    if (!ctx.deny_check(p.string(), &reason)) {
      return FsResult::deny("deny-list", reason.empty() ? "blocked by deny list" : reason);
    }
  }
  if (ctx.permission == "full") return FsResult::success();
  if (ctx.approved) return FsResult::success();
  if (!escapes_project(ctx.cwd, rel)) return FsResult::success();
  return FsResult::deny("approve",
                        "path is outside the project; ask the user before writing");
}

FsResult check_noise(const std::string& content) {
  NoiseReport rep = detect_noise(content);
  if (!rep.noisy) return FsResult::success();
  FsResult r = FsResult::error(ErrCode::kInvalidArg, rep.reason);
  r.data = Json{{"noise", true}, {"suspiciousChars", rep.suspicious_chars}};
  return r;
}

// Do two hashes refer to the same content? Accept the full 16-char form, the
// 12-char short form, and a case-insensitive match: the model copies this value
// by hand from tool output and a strict equality check on formatting would fail
// for reasons that have nothing to do with the file.
bool hash_matches(const std::string& given, const std::string& actual) {
  if (given.empty()) return true;  // no expectation stated
  std::string a, b;
  for (char c : given) a.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  for (char c : actual) b.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  if (a.size() > b.size()) return b.compare(0, b.size(), a, 0, b.size()) == 0;
  return b.compare(0, a.size(), a) == 0;
}

}  // namespace

void register_file_tools(ToolRegistry* registry) {
  // ----- read_file ---------------------------------------------------------
  {
    ToolDef def;
    def.name = "read_file";
    def.description =
        "读取文件（按行分页；content 每行 = 行号 + U+2502 + 原文，例如 `12│code`；"
        "│ 后的内容才是文件原文，tab 缩进原样保留）. "
        "Read a file by lines. Default `content` is `N│line`: everything AFTER the "
        "first │ is the exact line (leading tabs preserved), and the `N│` prefix is "
        "NOT part of the file - never copy it into newText. Use the N before │ for "
        "edit_file start/end; do not count lines yourself. Returns {hash, content, "
        "startLine, endLine, totalLines, truncated, lineFormat}; pass `hash` to "
        "edit_file. Pass numbers=false only when you need the exact bytes. Files "
        ">1MB need explicit offset/limit.";
    Json params = Json::object();
    params["type"] = "object";
    Json props = Json::object();
    props["path"] = Json{{"type", "string"}, {"description", "项目内相对路径"}};
    props["offset"] = Json{{"type", "integer"}, {"description", "起始行（1-based，默认1）"}};
    props["limit"] = Json{{"type", "integer"}, {"description", "最大行数（默认2000）"}};
    props["numbers"] = Json{
        {"type", "boolean"},
        {"description", "是否在 content 每行前加行号（默认true；false 返回原始文本）"}};
    params["properties"] = props;
    params["required"] = Json::array({"path"});
    def.parameters = params;
    registry->register_tool("read_file", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        std::string rel = jsonutil::get<std::string>(args, "path", "");
        int offset = static_cast<int>(jsonutil::get_int(args, "offset", 1));
        int limit = static_cast<int>(jsonutil::get_int(args, "limit", 2000));
        bool numbers = jsonutil::get<bool>(args, "numbers", true);
        bool explicit_page = args.contains("offset") || args.contains("limit");
        ghc::filesystem::path p = resolve_in(ctx.cwd, rel);
        if (p.empty()) {
          // A path outside the project is readable under full permission (or
          // after an approval); without those it stays refused.
          p = resolve_by_perm(ctx, rel);
          if (p.empty()) {
            return FsResult::error(ErrCode::kInvalidArg, "path escapes project: " + rel);
          }
        }
        if (ctx.deny_check) {
          std::string reason;
          if (!ctx.deny_check(p.string(), &reason)) {
            return FsResult::deny("deny-list",
                                  reason.empty() ? "blocked by deny list" : reason);
          }
        }
        std::error_code ec;
        if (!ghc::filesystem::is_regular_file(p, ec)) {
          return FsResult::error(ErrCode::kNotFound, "file not found: " + rel);
        }
        int64_t size = static_cast<int64_t>(ghc::filesystem::file_size(p, ec));
        if (size > kHardMaxBytes) {
          return FsResult::error(
              ErrCode::kInvalidArg,
              "file is too large to read (" + std::to_string(size) +
                  " bytes, limit " + std::to_string(kHardMaxBytes) +
                  "): use find_files/file_regex, or a terminal command to inspect it");
        }
        if (size > kSoftMaxBytes && !explicit_page) {
          return FsResult::error(
              ErrCode::kInvalidArg,
              "file is " + std::to_string(size) +
                  " bytes; pass explicit offset+limit to read a slice");
        }
        std::string content;
        std::string encoding;
        if (read_text_file(p, &content) != ReadStatus::kOk) {
          return FsResult::error(ErrCode::kNotFound, "file not found: " + rel);
        }
        // Decode BEFORE anything looks at the text: a GBK/UTF-16 file read raw is
        // invalid UTF-8, and dumping that into a tool result throws inside
        // nlohmann::json and kills the turn (nothing gets persisted).
        content = utf8::decode_to_utf8(content, &encoding);
        if (is_binary(content)) {
          return FsResult::error(ErrCode::kInvalidArg,
                                 "binary file, use read_image for images: " + rel);
        }
        std::string eol;
        TextFile tf = split_text(content);
        std::vector<std::string> lines = tf.lines;
        eol = tf.eol;
        int total = static_cast<int>(lines.size());
        if (offset < 1) offset = 1;
        if (limit < 1) limit = 2000;
        int start = offset - 1;
        if (start > total) start = total;
        int end = std::min(total, start + limit);
        std::string out;
        bool clipped = false;
        for (int i = start; i < end; ++i) {
          std::string line = lines[i];
          if (line.size() > kMaxLineChars) {
            line = utf8::truncate(line, kMaxLineChars, " …(line truncated)");
            clipped = true;
          }
          // A TAB separator was ambiguous: a file indented with tabs produced
          // `12\t\tcode`, and the model could read the gutter tab as one of the
          // file's tabs. U+2502 (│) is visually distinct and never appears as
          // leading indentation, so "everything after the first │" is exact.
          if (numbers) out += std::to_string(i + 1) + "\xE2\x94\x82";
          out += line;
          out += "\n";
        }
        Json data = Json::object();
        data["content"] = out;
        data["totalLines"] = total;
        data["startLine"] = start + 1;
        data["endLine"] = end;
        data["truncated"] = end < total;
        if (clipped) data["longLinesTruncated"] = true;
        data["eol"] = eol == "\r\n" ? "crlf" : "lf";
        data["numbers"] = numbers;
        if (numbers) {
          data["lineFormat"] =
              "N│text; the N│ prefix is the line number, text after the first │ "
              "is the exact line (tabs preserved)";
        }
        // Say WHICH encoding the bytes were: the model is reading a transcoded
        // copy, so an edit that writes CJK back must not assume the file was
        // UTF-8 to begin with. ("utf-8" is the overwhelmingly common case and is
        // omitted so it does not add noise to every read.)
        if (!encoding.empty() && encoding != "utf-8" && encoding != "utf-8-bom") {
          data["encoding"] = encoding;
        }
        // The hash covers the WHOLE file, not the slice: it is an identity for
        // "the file I read", which is what the edit protocol needs.
        data["hash"] = hash::short_hex(hash::xxh64_hex(content));
        data["summary"] = rel + " " + std::to_string(start + 1) + "-" +
                          std::to_string(end) + "/" + std::to_string(total) + " lines";
        return FsResult::success(data);
      });
  }

  // ----- list_dir ----------------------------------------------------------
  {
    ToolDef def;
    def.name = "list_dir";
    def.description = "列出目录内容. List directory as JSON {entries:[{name,isDir,size,mtime}], path}. "
                      "detail=true 也带上 type/date/size（默认 entries 已含这些字段）。";
    Json params = Json::object();
    params["type"] = "object";
    Json props = Json::object();
    props["path"] = Json{{"type", "string"}, {"description", "项目内相对路径（默认.）"}};
    props["detail"] = Json{{"type", "boolean"}, {"description", "详细模式（默认false，仅文件名）"}};
    params["properties"] = props;
    def.parameters = params;
    registry->register_tool("list_dir", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        std::string rel = jsonutil::get<std::string>(args, "path", ".");
        bool detail = jsonutil::get<bool>(args, "detail", false);
        ghc::filesystem::path p = resolve_by_perm(ctx, rel);
        if (p.empty()) return FsResult::error(ErrCode::kInvalidArg, "path escapes project: " + rel);
        std::error_code ec;
        if (!ghc::filesystem::exists(p, ec) || !ghc::filesystem::is_directory(p, ec)) {
          return FsResult::error(ErrCode::kNotFound, "dir not found: " + rel);
        }
        Json arr = Json::array();
        for (auto& e : ghc::filesystem::directory_iterator(p, ec)) {
          Json j = Json::object();
          std::string name = e.path().filename().string();
          j["name"] = name;
          bool isdir = ghc::filesystem::is_directory(e.path(), ec);
          j["isDir"] = isdir;
          std::error_code ec2;
          auto ftime = ghc::filesystem::last_write_time(e.path(), ec2);
          int64_t size = isdir ? 0
                          : static_cast<int64_t>(ghc::filesystem::file_size(e.path(), ec2));
          j["size"] = size;
          int64_t mtime = 0;
          try {
            mtime = static_cast<int64_t>(ftime.time_since_epoch().count());
          } catch (...) {}
          j["mtime"] = mtime;
          arr.push_back(j);
        }
        Json data = Json::object();
        // ONE representation: the structured `entries` array. `names` and
        // `entriesCsv` duplicated the same listing as one big string in every
        // result (and the model paid for both).
        data["entries"] = arr;
        data["path"] = rel;
        data["detail"] = detail;
        return FsResult::success(data);
      });
  }

  // ----- find_files --------------------------------------------------------
  {
    ToolDef def;
    def.name = "find_files";
    def.description = "文件名匹配或内容 grep（项目内；二进制跳过）";
    Json params = Json::object();
    params["type"] = "object";
    Json props = Json::object();
    props["pattern"] = Json{{"type", "string"}, {"description", "文件名子串或内容子串"}};
    props["grep"] = Json{{"type", "boolean"}, {"description", "true=内容搜索，false=文件名（默认false）"}};
    props["maxResults"] = Json{{"type", "integer"}, {"description", "上限（默认100）"}};
    params["properties"] = props;
    params["required"] = Json::array({"pattern"});
    def.parameters = params;
    registry->register_tool("find_files", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        std::string pattern = jsonutil::get<std::string>(args, "pattern", "");
        bool grep = jsonutil::get<bool>(args, "grep", false);
        int maxr = static_cast<int>(jsonutil::get_int(args, "maxResults", 100));
        if (pattern.empty()) return FsResult::error(ErrCode::kInvalidArg, "empty pattern");
        ghc::filesystem::path base = pathutil::normalize(ctx.cwd);
        Json arr = Json::array();
        std::error_code ec;
        // A recursive walk must be BOUNDED. It used to read and decode every
        // file in the tree, including `build/`, `.git/` and `.xmake/`: one grep
        // then pulled hundreds of MB through memory, saturated a core, and made
        // the whole app (and the desktop with it) stutter - the "temp has几百
        // 个文件，扫描变得极其卡顿" report. Generated trees are skipped by name at
        // any depth, each file is capped, and the WHOLE scan has a byte budget;
        // the result says when either limit stopped it.
        static const char* kSkipDirs[] = {
            ".git", ".flashsight", ".xmake", ".zcode", ".vs", "build",
            "out", "dist", "node_modules", "cmake-build-debug",
            "cmake-build-release"};
        const int64_t kGrepMaxFileBytes = 4LL * 1024 * 1024;
        const int64_t kGrepMaxTotalBytes = 64LL * 1024 * 1024;
        int64_t scanned_bytes = 0;
        bool capped = false;   // a result/byte limit stopped the scan
        bool skipped = false;  // a generated directory was not walked
        for (auto it = ghc::filesystem::recursive_directory_iterator(base, ec);
             it != ghc::filesystem::recursive_directory_iterator(); ++it) {
          if ((int)arr.size() >= maxr) { capped = true; break; }
          std::error_code dec;
          std::string name = it->path().filename().string();
          bool isdir = it->is_directory(dec);
          if (isdir) {
            for (size_t k = 0; k < sizeof(kSkipDirs) / sizeof(kSkipDirs[0]); ++k) {
              if (name == kSkipDirs[k]) {
                it.disable_recursion_pending();
                skipped = true;
                break;
              }
            }
          }
          std::string rel = it->path().lexically_relative(base).string();
          if (!grep) {
            if (isdir) continue;
            if (name.find(pattern) != std::string::npos) { arr.push_back(rel); }
          } else {
            if (isdir) continue;
            std::error_code szec;
            auto sz = ghc::filesystem::file_size(it->path(), szec);
            if (!szec && static_cast<int64_t>(sz) > kGrepMaxFileBytes) continue;
            if (!szec && scanned_bytes + static_cast<int64_t>(sz) > kGrepMaxTotalBytes) {
              capped = true;
              break;
            }
            std::string content;
            if (read_text_file(it->path(), &content, kGrepMaxFileBytes) !=
                ReadStatus::kOk) {
              continue;
            }
            scanned_bytes += static_cast<int64_t>(content.size());
            // Search the DECODED text: matching raw GBK bytes against a UTF-8
            // pattern silently misses every CJK line, and the matched line goes
            // into the JSON result (where invalid bytes kill the turn).
            content = utf8::decode_to_utf8(content);
            if (is_binary(content)) continue;
            std::string cur;
            int lineno = 0;
            for (char c : content + "\n") {
              if (c == '\n') {
                ++lineno;
                if (cur.find(pattern) != std::string::npos) {
                  arr.push_back(Json{{"path", rel}, {"line", lineno},
                                     {"text", utf8::truncate(cur, 200)}});
                  if ((int)arr.size() >= maxr) break;
                }
                cur.clear();
              } else if (c != '\r') {
                cur.push_back(c);
              }
            }
          }
        }
        Json out = Json{{"results", arr}, {"truncated", capped}};
        if (skipped) {
          out["note"] =
              "generated directories (build/.git/.xmake/.zcode/...) were not "
              "scanned";
        }
        if (capped) {
          out["note"] = (out.contains("note") ? out["note"].get<std::string>() + "; " : "") +
                        "scan stopped at " + std::to_string(arr.size()) +
                        " results or 64MB of file content";
        }
        return FsResult::success(out);
      });
  }

  // ----- write_file --------------------------------------------------------
  {
    ToolDef def;
    def.name = "write_file";
    def.description =
        "整文件写入（覆盖；新建文件用这个，改已有文件用 edit_file）. "
        "Write a whole file. Use edit_file to change an existing file: this "
        "replaces everything and cannot be merged.";
    Json params = Json::object();
    params["type"] = "object";
    Json props = Json::object();
    props["path"] = Json{{"type", "string"}, {"description", "项目内相对路径"}};
    props["content"] = Json{{"type", "string"}, {"description", "完整内容"}};
    props["lineEnding"] = Json{{"type", "string"},
                               {"description", "lf(默认)|crlf|preserve（保留原样）"}};
    params["properties"] = props;
    params["required"] = Json::array({"path", "content"});
    def.parameters = params;
    registry->register_tool("write_file", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        // Serialized: parallel subagents may edit the same tree.
        std::lock_guard<std::recursive_mutex> flk(file_write_mutex());
        std::string rel = jsonutil::get<std::string>(args, "path", "");
        std::string content = jsonutil::get<std::string>(args, "content", "");
        std::string le = jsonutil::get<std::string>(args, "lineEnding", "lf");
        FsResult perm = check_write_perm(ctx, ghc::filesystem::path(rel), rel);
        if (!perm.ok()) return perm;
        ghc::filesystem::path p = resolve_by_perm(ctx, rel);
        if (p.empty()) return FsResult::error(ErrCode::kInvalidArg, "path escapes project: " + rel);
        FsResult noise = check_noise(content);
        if (!noise.ok()) return noise;
        std::string before;
        (void)read_text_file(p, &before);
        // A new file defaults to LF (the repo convention on every platform we
        // target); an existing file keeps whatever it already uses unless the
        // caller says otherwise.
        std::string existing_eol = "lf";
        if (!before.empty()) {
          existing_eol = split_text(before).eol == "\r\n" ? "crlf" : "lf";
        }
        std::string out = apply_eol(content, le, existing_eol);
        if (le == "preserve" && before.empty()) out = apply_eol(content, "lf", "lf");
        if (!write_text_file(p, out)) {
          return FsResult::error(ErrCode::kIo, "write failed: " + rel);
        }
        remember_undo(p, before);
        Json data = Json::object();
        data["path"] = rel;
        data["before"] = before;
        data["after"] = out;
        data["hash"] = hash::short_hex(hash::xxh64_hex(out));
        data["summary"] = rel;
        return FsResult::success(data);
      });
  }

  // ----- edit_file (the primary edit tool) --------------------------------
  {
    ToolDef def;
    def.name = "edit_file";
    def.description =
        "Args: path, hash (required; from read_file), edits:[...]. "
        "TWO ACCEPTED SHAPES for one edit:\n"
        "  1. {start, end, newText} - replace lines [start, end] (1-based inclusive)\n"
        "  2. {start, replaced, content} - replace the text `replaced` with "
        "`content`. PREFER THIS ONE: you already have the text you are replacing, "
        "and `replaced` is checked against the file, so a stale line number is "
        "caught instead of silently replacing the wrong lines. `replaced` starts "
        "at line `start` and spans as many lines as it has; omit `end` (an "
        "explicit `end` must agree with it). Send replaced=\"\" to insert without "
        "deleting.\n"
        "Multiple edits use the original line numbers and are applied bottom-up. "
        "A single edit may also be sent flat as {path, hash, start, replaced, "
        "content}. FIELD ORDER CARRIES NO MEANING: the schema is serialised "
        "alphabetically. AFTER ANY EDIT the line numbers below the change shift: "
        "re-read the file before another edit. Unknown fields are rejected.";
    Json params = Json::object();
    params["type"] = "object";
    Json props = Json::object();
    props["path"] = Json{{"type", "string"}, {"description", "项目内相对路径"}};
    props["hash"] = Json{{"type", "string"},
                         {"description", "read_file 返回的 hash（必填；不符则拒绝写入）"}};
    Json edit = Json::object();
    edit["type"] = "object";
    edit["properties"] = Json{
        {"start", Json{{"type", "integer"}, {"description", "起始行（1-based，含；必填）"}}},
        {"end", Json{{"type", "integer"},
                     {"description", "结束行（含）；给了 replaced 时可省略"}}},
        {"newText", Json{{"type", "string"},
                         {"description", "替换后的内容；空串=删除这些行"}}},
        {"replaced", Json{{"type", "string"},
                          {"description", "要被替换的原文（会与文件校对）；空串=插入"}}},
        {"content", Json{{"type", "string"}, {"description", "newText 的别名"}}},
    };
    edit["required"] = Json::array({"start"});
    props["edits"] = Json{{"type", "array"}, {"items", edit},
                          {"description", "要应用的行替换列表"}};
    props["lineEnding"] = Json{{"type", "string"},
                               {"description", "lf(默认)|crlf|preserve（保留原样）"}};
    params["properties"] = props;
    params["required"] = Json::array({"path", "hash", "edits"});
    def.parameters = params;
    registry->register_tool("edit_file", def,
      [](const ToolContext& ctx, const Json& raw_args) -> FsResult {
        // Serialized: parallel subagents may edit the same tree. The hash check
        // inside is exactly what detects a concurrent writer; this lock keeps
        // the read-check-write atomic.
        std::lock_guard<std::recursive_mutex> flk(file_write_mutex());
        // Accept the historical spellings of the SAME fields, then validate the
        // canonical object. Most of the model's stored calls use
        // {end,newText,start}; key ORDER is irrelevant, names are not.
        Json args = normalize_edit_file_args(raw_args);
        std::string bad;
        if (!only_keys(args, {"path", "hash", "edits", "lineEnding"}, &bad)) {
          return FsResult::error(
              ErrCode::kInvalidArg,
              "edit_file: " + bad +
                  "; expected exactly {path, hash, edits:[{start,end,newText}]}");
        }
        std::string rel = jsonutil::get<std::string>(args, "path", "");
        std::string want_hash = jsonutil::get<std::string>(args, "hash", "");
        std::string le = jsonutil::get<std::string>(args, "lineEnding", "lf");
        if (rel.empty()) return FsResult::error(ErrCode::kInvalidArg, "empty path");
        if (want_hash.empty()) {
          return FsResult::error(
              ErrCode::kInvalidArg,
              "edit_file requires hash from read_file; re-read the file first");
        }
        if (!args.contains("edits") || !args["edits"].is_array() ||
            args["edits"].empty()) {
          return FsResult::error(ErrCode::kInvalidArg, "edits must be a non-empty array");
        }
        // Each edit rewrites the whole line vector (erase + insert), so a model
        // that sends thousands of them is quadratic work over the whole file.
        // Batches of this size are a mistake, not a real edit.
        if (args["edits"].size() > 200) {
          return FsResult::error(
              ErrCode::kInvalidArg,
              "too many edits in one call (" + std::to_string(args["edits"].size()) +
                  ", max 200); split it into smaller edit_file calls");
        }
        FsResult perm = check_write_perm(ctx, ghc::filesystem::path(rel), rel);
        if (!perm.ok()) return perm;
        ghc::filesystem::path p = resolve_by_perm(ctx, rel);
        if (p.empty()) return FsResult::error(ErrCode::kInvalidArg, "path escapes project: " + rel);
        std::string content;
        ReadStatus rs = read_text_file(p, &content);
        if (rs == ReadStatus::kTooLarge) {
          return FsResult::error(
              ErrCode::kInvalidArg,
              "file is too large to edit (limit " + std::to_string(kHardMaxBytes) +
                  " bytes); use a terminal command or edit a smaller file: " + rel);
        }
        if (rs != ReadStatus::kOk) {
          return FsResult::error(ErrCode::kNotFound, "file not found: " + rel);
        }
        if (is_binary(content)) {
          return FsResult::error(ErrCode::kInvalidArg, "binary file: " + rel);
        }
        std::string cur_hash = hash::short_hex(hash::xxh64_hex(content));
        // Check 1: identity of the file the model read.
        if (!hash_matches(want_hash, cur_hash)) {
          FsResult r = FsResult::error(
              ErrCode::kInvalidArg,
              "file changed since it was read (hash mismatch); re-read it before editing");
          r.data = Json{{"path", rel}, {"currentHash", cur_hash},
                        {"expectedHash", want_hash}, {"stale", true}};
          return r;
        }
        std::string eol;
        TextFile tf = split_text(content);
        std::vector<std::string> lines = tf.lines;
        eol = tf.eol;
        int total = static_cast<int>(lines.size());

        struct Edit {
          int start;  // 1-based
          int end;    // 1-based inclusive
          std::vector<std::string> replacement;
          std::string before;
          std::string after;
        };
        std::vector<Edit> edits;
        std::vector<std::string> warnings;
        int edit_index = 0;
        for (auto& e : args["edits"]) {
          ++edit_index;
          if (!e.is_object()) {
            return FsResult::error(ErrCode::kInvalidArg, "each edit must be an object");
          }
          if (!only_keys(e, {"start", "end", "newText", "expect"}, &bad)) {
            return FsResult::error(
                ErrCode::kInvalidArg,
                "edit " + std::to_string(edit_index) + ": " + bad +
                    "; expected {start, end, newText} or {start, replaced, content}");
          }
          if (!e.contains("start") || !e["start"].is_number() ||
              !e.contains("end") || !e["end"].is_number()) {
            return FsResult::error(
                ErrCode::kInvalidArg,
                "edit " + std::to_string(edit_index) +
                    " needs BOTH start and end (1-based inclusive line numbers)");
          }
          int start = static_cast<int>(jsonutil::get_int(e, "start", 0));
          int end = static_cast<int>(jsonutil::get_int(e, "end", 0));
          if (start < 1 || end < start) {
            return FsResult::error(ErrCode::kInvalidArg,
                                   "bad line range: start=" + std::to_string(start) +
                                       " end=" + std::to_string(end));
          }
          if (end > total) {
            return FsResult::error(
                ErrCode::kInvalidArg,
                "line range " + std::to_string(start) + "-" + std::to_string(end) +
                    " is past the end of the file (" + std::to_string(total) + " lines)");
          }
          Edit ed;
          ed.start = start;
          ed.end = end;
          std::string actual = join_text(
              std::vector<std::string>(lines.begin() + (start - 1),
                                       lines.begin() + end),
              eol, false);
          // `expect` (from {start, replaced, content}) is checked against the
          // file. A stale line number is the failure this tool kept producing:
          // the range no longer holds the text the caller saw, and replacing it
          // blindly corrupts the file. Refuse and hand back what IS there.
          if (e.contains("expect") && e["expect"].is_string()) {
            std::string expect = e["expect"].get<std::string>();
            std::string want = join_text(split_text(expect).lines, eol, false);
            if (want != actual) {
              FsResult r = FsResult::error(
                  ErrCode::kInvalidArg,
                  "edit " + std::to_string(edit_index) +
                      ": the text at lines " + std::to_string(start) + "-" +
                      std::to_string(end) + " is not what `replaced` says; re-read "
                      "the file and use the current line numbers");
              r.data = Json{{"path", rel},
                            {"currentHash", cur_hash},
                            {"expectedHash", want_hash},
                            {"stale", true},
                            {"actual", utf8::truncate(actual, 2000)}};
              return r;
            }
          }
          std::string new_text = jsonutil::get<std::string>(e, "newText", "");
          std::vector<std::string> bw = balance_warnings(new_text);
          for (size_t w = 0; w < bw.size(); ++w) {
            warnings.push_back("edit " + std::to_string(edit_index) + ": " + bw[w]);
          }
          FsResult noise = check_noise(new_text);
          if (!noise.ok()) return noise;
          ed.before = actual;
          ed.after = new_text;
          if (!new_text.empty()) {
            // Inserted text is split on \n and re-joined with the FILE's EOL, so
            // a CRLF file never ends up with mixed line endings.
            ed.replacement = split_text(new_text).lines;
          }
          edits.push_back(ed);
        }
        // Overlapping edits are ambiguous (which one wins?). Refuse rather than
        // pick an order the model did not intend.
        std::sort(edits.begin(), edits.end(),
                  [](const Edit& a, const Edit& b) { return a.start < b.start; });
        for (size_t i = 1; i < edits.size(); ++i) {
          if (edits[i].start <= edits[i - 1].end) {
            return FsResult::error(
                ErrCode::kInvalidArg,
                "overlapping edits at lines " + std::to_string(edits[i - 1].start) +
                    "-" + std::to_string(edits[i - 1].end) + " and " +
                    std::to_string(edits[i].start) + "-" +
                    std::to_string(edits[i].end));
          }
        }
        // Apply bottom-up so earlier edits never shift later line numbers.
        std::vector<std::string> out_lines = lines;
        for (size_t i = edits.size(); i-- > 0;) {
          const Edit& ed = edits[i];
          out_lines.erase(out_lines.begin() + (ed.start - 1),
                          out_lines.begin() + ed.end);
          out_lines.insert(out_lines.begin() + (ed.start - 1), ed.replacement.begin(),
                           ed.replacement.end());
        }
        // Preserve the file's trailing-newline state. Deleting the last line of
        // a file that ended with a newline must not leave a stray blank line,
        // and editing a file that did NOT end with one must not add it.
        bool final_newline = tf.final_newline;
        if (!out_lines.empty() && out_lines.back().empty()) {
          // The edit emptied the last line: keep the file terminated, but drop
          // the empty line itself so the count stays honest.
          out_lines.pop_back();
          final_newline = !out_lines.empty();
        }
        std::string after = join_text(out_lines, eol, final_newline);
        after = apply_eol(after, le, tf.eol == "\r\n" ? "crlf" : "lf");
        if (!write_text_file(p, after)) {
          return FsResult::error(ErrCode::kIo, "write failed: " + rel);
        }
        remember_undo(p, content);
        // Read the file back. The write helper succeeded, but this is the only
        // check that the bytes on disk are the ones we intended (another process
        // may have overwritten it between write and read).
        std::string verified;
        if (read_text_file(p, &verified) != ReadStatus::kOk) {
          warnings.push_back("could not read the file back after writing");
        } else {
          TextFile vf = split_text(verified);
          if (static_cast<int>(vf.lines.size()) !=
              static_cast<int>(out_lines.size())) {
            warnings.push_back("totalLines after readback (" +
                               std::to_string(vf.lines.size()) + ") differs from the "
                               "edited result (" + std::to_string(out_lines.size()) +
                               "); re-read before the next edit");
          } else {
            // Report the text that is ACTUALLY on disk for each range, not just
            // the newText we were asked to write. EOL normalisation, trailing
            // newline handling or a concurrent writer can make them differ, and
            // the model reads this back as the truth.
            int delta = 0;
            for (size_t i = 0; i < edits.size(); ++i) {
              Edit& ed = edits[i];
              size_t at = static_cast<size_t>(ed.start - 1 + delta);
              size_t count = ed.replacement.size();
              std::string actual_after;
              if (at <= vf.lines.size() && count <= vf.lines.size() - at) {
                actual_after = join_text(
                    std::vector<std::string>(vf.lines.begin() + at,
                                             vf.lines.begin() + at + count),
                    vf.eol, false);
              }
              std::string wanted =
                  join_text(split_text(ed.after).lines, vf.eol, false);
              if (actual_after != wanted) {
                warnings.push_back(
                    "edit " + std::to_string(i + 1) +
                    ": text read back from disk differs from newText; re-read "
                    "the file before the next edit");
              }
              ed.after = actual_after;
              delta += static_cast<int>(ed.replacement.size()) -
                       (ed.end - ed.start + 1);
            }
          }
        }
        Json changes = Json::array();
        for (auto& ed : edits) {
          Json c = Json::object();
          c["start"] = ed.start;
          c["end"] = ed.end;
          // Only the BEFORE text is returned. The after text is exactly the
          // caller's newText (or its read-back), so echoing it wasted context;
          // the user's complaint was that "after" is meaningless because it was
          // already sent.
          c["before"] = utf8::truncate(ed.before, 2000);
          changes.push_back(c);
        }
        Json data = Json::object();
        data["path"] = rel;
        data["changes"] = changes;
        data["totalLinesBefore"] = total;
        data["totalLines"] = static_cast<int>(out_lines.size());
        data["hash"] = hash::short_hex(hash::xxh64_hex(after));
        data["beforeHash"] = cur_hash;
        if (!warnings.empty()) {
          Json w = Json::array();
          for (size_t i = 0; i < warnings.size(); ++i) w.push_back(warnings[i]);
          data["warnings"] = w;
        }
        data["summary"] = std::to_string(edits.size()) + " edit(s) applied; line "
                          "numbers below the change shifted - re-read before the "
                          "next edit" +
                          (warnings.empty() ? "" : "; WARNINGS - re-read the file");
        return FsResult::success(data);
      });
  }

  // ----- edit_revert (one-step undo for write_file/edit_file) --------------
  {
    ToolDef def;
    def.name = "edit_revert";
    def.description =
        "撤销本进程最近一次对该文件的 write_file/edit_file（一步）。Undo the LAST "
        "write/edit of this file in this process. Use it right after a bad edit "
        "instead of git checkout; it restores the exact previous content.";
    Json params = Json::object();
    params["type"] = "object";
    Json props = Json::object();
    props["path"] = Json{{"type", "string"}, {"description", "项目内相对路径"}};
    params["properties"] = props;
    params["required"] = Json::array({"path"});
    def.parameters = params;
    registry->register_tool("edit_revert", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        std::string rel = jsonutil::get<std::string>(args, "path", "");
        if (rel.empty()) return FsResult::error(ErrCode::kInvalidArg, "empty path");
        FsResult perm = check_write_perm(ctx, ghc::filesystem::path(rel), rel);
        if (!perm.ok()) return perm;
        ghc::filesystem::path p = resolve_by_perm(ctx, rel);
        if (p.empty()) {
          return FsResult::error(ErrCode::kInvalidArg, "path escapes project: " + rel);
        }
        std::string key = p.lexically_normal().string();
        UndoSnapshot snap;
        {
          std::lock_guard<std::mutex> lk(undo_mu());
          std::map<std::string, UndoSnapshot>::iterator it = undo_map().find(key);
          if (it == undo_map().end() || !it->second.valid) {
            return FsResult::error(
                ErrCode::kNotFound,
                "no undo snapshot for " + rel +
                    " (only the most recent successful write/edit is kept)");
          }
          snap = it->second;
          undo_map().erase(it);
        }
        if (!write_text_file(p, snap.before)) {
          return FsResult::error(ErrCode::kIo, "revert write failed: " + rel);
        }
        Json data = Json::object();
        data["path"] = rel;
        data["hash"] = hash::short_hex(hash::xxh64_hex(snap.before));
        data["totalLines"] = static_cast<int>(split_text(snap.before).lines.size());
        data["summary"] = "reverted " + rel;
        return FsResult::success(data);
      });
  }

  // ----- remove_file -------------------------------------------------------
  {
    ToolDef def;
    def.name = "remove_file";
    def.description = "直接删除文件/空目录（高风险；approve 门；不进回收站）";
    Json params = Json::object();
    params["type"] = "object";
    Json props = Json::object();
    props["path"] = Json{{"type", "string"}, {"description", "项目内相对路径"}};
    params["properties"] = props;
    params["required"] = Json::array({"path"});
    def.parameters = params;
    registry->register_tool("remove_file", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        std::lock_guard<std::recursive_mutex> flk(file_write_mutex());
        std::string rel = jsonutil::get<std::string>(args, "path", "");
        FsResult perm = check_write_perm(ctx, ghc::filesystem::path(rel), rel);
        if (!perm.ok()) return perm;
        ghc::filesystem::path p = resolve_by_perm(ctx, rel);
        if (p.empty()) return FsResult::error(ErrCode::kInvalidArg, "path escapes project: " + rel);
        std::error_code ec;
        if (!ghc::filesystem::exists(p, ec)) {
          return FsResult::error(ErrCode::kNotFound, "not found: " + rel);
        }
        std::string before;
        bool was_file = ghc::filesystem::is_regular_file(p, ec);
        // Best-effort capture for undo; a huge file is simply not captured
        // instead of being slurped into RAM first.
        if (was_file) (void)read_text_file(p, &before, 2LL * 1024 * 1024);
        ghc::filesystem::remove(p, ec);
        if (ec) return FsResult::error(ErrCode::kIo, "rm failed: " + ec.message());
        Json data = Json::object();
        data["path"] = rel;
        data["before"] = before;
        data["wasFile"] = was_file;
        return FsResult::success(data);
      });
  }
}

}  // namespace fs
