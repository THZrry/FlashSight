// test_css_tokens.cpp - the stylesheet contract.
//
// The CSS is split into tokens.css (every colour) / base.css (components) /
// theme-*.css (structure). These tests read the real files and assert the
// invariants that split depends on, because a violation is invisible in code
// review and only shows up as "the theme looks off":
//
//   * a theme must not define a text/code colour - tokens.css owns those, and a
//     theme that hard-codes one takes it out of the palette's hands;
//   * a theme's default accent must not sit in `:where(...)` (0,0,0), which
//     loses to the 0,2,0 mode block in tokens.css;
//   * base.css must not hard-code a syntax colour;
//   * every comment must be closed (an unterminated one silently swallows the
//     rule after it).
#include "test_framework.hpp"

#include <fstream>
#include <string>

#include <ghc/filesystem.hpp>

namespace {

std::string slurp(const ghc::filesystem::path& p) {
  std::ifstream ifs(p.string(), std::ios::binary);
  if (!ifs) return std::string();
  return std::string((std::istreambuf_iterator<char>(ifs)),
                     std::istreambuf_iterator<char>());
}

// The tests run from build/... but the stylesheet lives in the source tree, so
// walk up from this file until web/css/tokens.css is found. Empty = not found
// (a packaged build has no source tree), and the caller skips.
ghc::filesystem::path project_root() {
  ghc::filesystem::path d = ghc::filesystem::path(__FILE__).parent_path();
  for (int i = 0; i < 8; ++i) {
    if (ghc::filesystem::exists(d / "web" / "css" / "tokens.css")) return d;
    if (!d.has_parent_path() || d.parent_path() == d) break;
    d = d.parent_path();
  }
  ghc::filesystem::path cwd = ghc::filesystem::current_path();
  for (int i = 0; i < 8; ++i) {
    if (ghc::filesystem::exists(cwd / "web" / "css" / "tokens.css")) return cwd;
    if (!cwd.has_parent_path() || cwd.parent_path() == cwd) break;
    cwd = cwd.parent_path();
  }
  return ghc::filesystem::path();
}

std::string css(const std::string& name) {
  ghc::filesystem::path root = project_root();
  if (root.empty()) return std::string();
  return slurp(root / "web" / "css" / name);
}

// Strip /* ... */ so a declaration inside a comment cannot satisfy an assertion.
std::string strip_comments(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  bool in_comment = false;
  for (size_t i = 0; i < s.size(); ++i) {
    if (!in_comment && s[i] == '/' && i + 1 < s.size() && s[i + 1] == '*') {
      in_comment = true;
      ++i;
      continue;
    }
    if (in_comment && s[i] == '*' && i + 1 < s.size() && s[i + 1] == '/') {
      in_comment = false;
      ++i;
      continue;
    }
    if (!in_comment) out.push_back(s[i]);
  }
  return out;
}

// Does `body` declare `name` (a custom property) at all?
bool declares(const std::string& body, const std::string& name) {
  return body.find(name + ":") != std::string::npos ||
         body.find(name + " :") != std::string::npos;
}

}  // namespace

// Every comment is closed. An unterminated one swallowed the `.hl-kw` rule that
// followed it, so keywords silently never got a colour.
FS_TEST(css_comments_are_balanced) {
  static const char* kFiles[] = {"tokens.css", "min.css", "base.css",
                                 "theme-classic.css", "theme-material.css",
                                 "theme-modern.css"};
  for (size_t i = 0; i < sizeof(kFiles) / sizeof(kFiles[0]); ++i) {
    std::string s = css(kFiles[i]);
    if (s.empty()) continue;  // no source tree in a packaged build
    int depth = 0;
    for (size_t k = 0; k + 1 < s.size(); ++k) {
      if (s[k] == '/' && s[k + 1] == '*') {
        ++depth;
        ++k;
      } else if (s[k] == '*' && s[k + 1] == '/') {
        --depth;
        ++k;
      }
    }
    EXPECT_EQ(depth, 0);
  }
}

// tokens.css defines the syntax colours; base.css only reads them.
FS_TEST(css_syntax_colours_are_tokens) {
  std::string tok = strip_comments(css("tokens.css"));
  std::string base = strip_comments(css("base.css"));
  if (tok.empty() || base.empty()) return;
  static const char* kTokens[] = {"--hl-kw", "--hl-ty", "--hl-st", "--hl-nu",
                                  "--hl-cm", "--hl-pp", "--hl-fn", "--hl-at",
                                  "--hl-tg", "--hl-me", "--hl-ad", "--hl-de"};
  for (size_t i = 0; i < sizeof(kTokens) / sizeof(kTokens[0]); ++i) {
    // Both the mode's literal (--hl-kw-base) and the live value exist.
    EXPECT_TRUE(declares(tok, std::string(kTokens[i]) + "-base"));
    EXPECT_TRUE(declares(tok, kTokens[i]));
    // base.css declares the class and reads the token. `.hl-cm` also carries
    // font-style, so match the declaration prefix, not the whole rule.
    std::string cls = ".hl-" + std::string(kTokens[i]).substr(5);
    EXPECT_TRUE(base.find(cls + " { color: var(" + kTokens[i] + ");") !=
                std::string::npos);
  }
}

// A theme must not define a text/code colour: tokens.css owns them (the mode
// picks the neutral scale, the palette re-tints it). Hard-coding one here is
// what left Material with code text that disagreed with its own palette.
FS_TEST(css_themes_do_not_hardcode_text_colours) {
  static const char* kThemes[] = {"theme-material.css", "theme-modern.css"};
  static const char* kOwned[] = {"--text", "--text-dim", "--text-faint",
                                 "--code-text"};
  for (size_t t = 0; t < sizeof(kThemes) / sizeof(kThemes[0]); ++t) {
    std::string s = strip_comments(css(kThemes[t]));
    if (s.empty()) continue;
    for (size_t i = 0; i < sizeof(kOwned) / sizeof(kOwned[0]); ++i) {
      // `--text-base` is allowed (it IS the base the palette derives from);
      // `--text` itself is not.
      EXPECT_FALSE(declares(s, kOwned[i]));
    }
  }
}

// The theme default accent must not live in `:where(...)`: 0,0,0 loses to the
// 0,2,0 mode block in tokens.css, so Material's purple and Modern's blue never
// applied and every style ran on the default blue.
FS_TEST(css_theme_default_accent_is_not_where_scoped) {
  static const char* kThemes[] = {"theme-material.css", "theme-modern.css"};
  for (size_t t = 0; t < sizeof(kThemes) / sizeof(kThemes[0]); ++t) {
    std::string s = strip_comments(css(kThemes[t]));
    if (s.empty()) continue;
    EXPECT_TRUE(s.find(":where(") == std::string::npos);
  }
  std::string tok = strip_comments(css("tokens.css"));
  if (tok.empty()) return;
  // ...and it does live in tokens.css, at 0,2,0, so a palette (0,4,0) can win.
  EXPECT_TRUE(tok.find(":root[data-style=\"material\"] {") != std::string::npos);
  EXPECT_TRUE(tok.find(":root[data-style=\"modern\"] {") != std::string::npos);
  EXPECT_TRUE(tok.find("--accent: #6750a4;") != std::string::npos);
  EXPECT_TRUE(tok.find("--accent: #2563eb;") != std::string::npos);
}

// A palette rule must out-specify both the mode block (0,2,0) and the theme's
// default accent (0,2,0) and its light/dark token block (0,3,0), which is why
// it carries [data-style][data-mode] (0,4,0).
FS_TEST(css_palette_rules_out_specify_the_theme) {
  std::string tok = strip_comments(css("tokens.css"));
  if (tok.empty()) return;
  // Every palette rule that sets --accent must be the 0,4,0 form.
  size_t pos = 0;
  int seen = 0;
  while ((pos = tok.find(".palette-", pos)) != std::string::npos) {
    size_t line_start = tok.rfind('\n', pos);
    line_start = line_start == std::string::npos ? 0 : line_start + 1;
    std::string sel = tok.substr(line_start, pos - line_start);
    if (sel.find("[data-style]") != std::string::npos) {
      // [data-mode] or [data-mode="dark"]: the dark palette rules carry a
      // value, so match the attribute NAME, not the bare bracket form.
      EXPECT_TRUE(sel.find("data-mode") != std::string::npos);
      ++seen;
    }
    pos += 9;
  }
  EXPECT_TRUE(seen >= 20);  // 11 palettes x light + dark
}

// A palette also re-tints text / code text / syntax from its accent, so
// switching palette changes more than the buttons.
FS_TEST(css_palette_tints_text_and_code) {
  std::string tok = strip_comments(css("tokens.css"));
  if (tok.empty()) return;
  size_t at = tok.find("[class*=\"palette-\"]");
  ASSERT_TRUE(at != std::string::npos);
  size_t end = tok.find('}', at);
  ASSERT_TRUE(end != std::string::npos);
  std::string body = tok.substr(at, end - at);
  EXPECT_TRUE(body.find("--text:") != std::string::npos);
  EXPECT_TRUE(body.find("--text-dim:") != std::string::npos);
  EXPECT_TRUE(body.find("--code-text:") != std::string::npos);
  EXPECT_TRUE(body.find("--hl-kw:") != std::string::npos);
  EXPECT_TRUE(body.find("color-mix(") != std::string::npos);
  // --code-bg is a SURFACE: the theme owns it, so the tint must not touch it.
  EXPECT_TRUE(body.find("--code-bg:") == std::string::npos);
}

// Every token a theme or base.css reads is defined somewhere.
FS_TEST(css_no_undefined_tokens) {
  static const char* kFiles[] = {"tokens.css", "base.css", "theme-classic.css",
                                 "theme-material.css", "theme-modern.css"};
  std::string all;
  for (size_t i = 0; i < sizeof(kFiles) / sizeof(kFiles[0]); ++i) {
    std::string s = strip_comments(css(kFiles[i]));
    if (s.empty()) return;  // no source tree
    all += s;
  }
  // The three the app sets from C++ at runtime (see fs_dom_appearance).
  static const char* kExternal[] = {"--font-user", "--mono-user",
                                    "--font-size-user", "--grow", "--warn",
                                    "--accent-2"};
  auto defined = [&](const std::string& name) {
    return all.find(name + ":") != std::string::npos;
  };
  size_t pos = 0;
  while ((pos = all.find("var(", pos)) != std::string::npos) {
    size_t p = pos + 4;
    while (p < all.size() && all[p] == ' ') ++p;
    size_t e = p;
    while (e < all.size() && (all[e] == '-' || all[e] == '_' ||
                              (all[e] >= 'a' && all[e] <= 'z') ||
                              (all[e] >= 'A' && all[e] <= 'Z') ||
                              (all[e] >= '0' && all[e] <= '9'))) {
      ++e;
    }
    std::string name = all.substr(p, e - p);
    if (name.size() > 2 && name[0] == '-' && name[1] == '-') {
      bool external = false;
      for (size_t k = 0; k < sizeof(kExternal) / sizeof(kExternal[0]); ++k) {
        if (name == kExternal[k]) external = true;
      }
      if (!external) EXPECT_TRUE(defined(name));
    }
    pos = e;
  }
}

// --border-w is a real token: base.css must READ it, not hard-code 1px.
// Three themes declare it and it was dead for a while (nobody read it), which
// is why Modern's "no boxes" had to be patched with five literal `border: 0`
// rules and still left every button and input bordered.
FS_TEST(css_border_width_token_is_used) {
  std::string base = strip_comments(css("base.css"));
  if (base.empty()) return;
  EXPECT_TRUE(base.find("var(--border-w") != std::string::npos);
  // The structural hairlines must go through it, not stay literal 1px.
  EXPECT_TRUE(base.find("border-right: var(--border-w") != std::string::npos);
  EXPECT_TRUE(base.find("border-bottom: var(--border-w") != std::string::npos);
  // ...and the token is defined in the classic theme (the unset default).
  std::string classic = strip_comments(css("theme-classic.css"));
  EXPECT_TRUE(declares(classic, "--border-w"));
}

// Material must not style `.nav-row`: it is the flex CONTAINER that wraps the
// whole nav column (base.css), not a sidebar row. Giving it the row padding
// indented the entire content area - the "Material 侧边模式左边有多余留空" report.
FS_TEST(css_material_does_not_style_the_nav_row_container) {
  std::string mat = strip_comments(css("theme-material.css"));
  if (mat.empty()) return;
  EXPECT_TRUE(mat.find(".nav-row") == std::string::npos);
  // The rows themselves are still styled.
  EXPECT_TRUE(mat.find(".nav-session") != std::string::npos);
}

// Modern's --hover must be a neutral wash, not the accent: the style promises a
// monochrome surface where the accent marks ONE thing, and an accent-tinted
// --hover painted a coloured rectangle on every row in the app.
FS_TEST(css_modern_hover_is_not_accent_tinted) {
  std::string mod = strip_comments(css("theme-modern.css"));
  if (mod.empty()) return;
  size_t pos = 0;
  int seen = 0;
  while ((pos = mod.find("--hover:", pos)) != std::string::npos) {
    size_t end = mod.find(';', pos);
    ASSERT_TRUE(end != std::string::npos);
    std::string value = mod.substr(pos, end - pos);
    EXPECT_TRUE(value.find("var(--accent)") == std::string::npos);
    ++seen;
    pos = end;
  }
  EXPECT_TRUE(seen >= 2);  // light + dark
  // The process heads have no background at rest, so hover must not add one.
  size_t at = mod.find(".think-head:hover");
  ASSERT_TRUE(at != std::string::npos);
  size_t body_end = mod.find('}', at);
  ASSERT_TRUE(body_end != std::string::npos);
  std::string body = mod.substr(at, body_end - at);
  EXPECT_TRUE(body.find("background") == std::string::npos);
}

// Material's code ground must differ from the page ground, and code text must
// not be the body text colour: at equal values inline code and the JSON body
// read as plain text with a stray border, which is the "Material 代码文字颜色
// 不行" report. The --code-text-base override is gone; tokens.css owns it.
FS_TEST(css_material_code_has_its_own_ground_and_text) {
  std::string mat = strip_comments(css("theme-material.css"));
  if (mat.empty()) return;
  EXPECT_TRUE(mat.find("--code-text-base") == std::string::npos);
  EXPECT_TRUE(mat.find("--code-bg-base:") != std::string::npos);
  // The header strip and the gutter share the block's ground - one surface per
  // card, not two backgrounds with a border between them.
  size_t at = mat.find(".code-head,");
  ASSERT_TRUE(at != std::string::npos);
  size_t body_end = mat.find('}', at);
  ASSERT_TRUE(body_end != std::string::npos);
  std::string body = mat.substr(at, body_end - at);
  EXPECT_TRUE(body.find("background: var(--code-bg)") != std::string::npos);
  EXPECT_TRUE(body.find("var(--panel-3)") == std::string::npos);
}
