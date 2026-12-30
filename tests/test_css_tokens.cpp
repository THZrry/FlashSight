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
  EXPECT_TRUE(seen >= 11);  // 11 palettes (the dark face is a --accent-* value)
}

// A palette also re-tints text / code text / syntax from its accent, so
// switching palette changes more than the buttons.
//
// The derivation is now ONE block at 0,1,0 (not a per-palette tint rule):
// every colour role is color-mix(accent, ramp step). A palette only sets
// --accent, so this block is what makes the whole page follow it.
FS_TEST(css_palette_tints_text_and_code) {
  std::string tok = strip_comments(css("tokens.css"));
  if (tok.empty()) return;
  size_t at = tok.find("--bg: color-mix(");
  ASSERT_TRUE(at != std::string::npos);
  size_t open = tok.rfind('{', at);
  ASSERT_TRUE(open != std::string::npos);
  size_t end = tok.find('}', at);
  ASSERT_TRUE(end != std::string::npos);
  std::string body = tok.substr(open, end - open);
  static const char* kDerived[] = {"--text:", "--text-dim:", "--text-faint:",
                                    "--code-text:", "--code-bg:",
                                    "--bg:", "--border:", "--hl-kw:"};
  for (size_t i = 0; i < sizeof(kDerived) / sizeof(kDerived[0]); ++i) {
    EXPECT_TRUE(body.find(kDerived[i]) != std::string::npos);
  }
  EXPECT_TRUE(body.find("color-mix(") != std::string::npos);
  EXPECT_TRUE(body.find("var(--accent)") != std::string::npos);
}

// Every colour role is derived from --accent + a ramp step. No palette may
// carry a hand-picked colour of its own: that table (11 x 2 x 5 literals) is
// what only moved the buttons and left text/code on the neutral scale.
FS_TEST(css_palettes_only_set_the_accent) {
  std::string tok = strip_comments(css("tokens.css"));
  if (tok.empty()) return;
  size_t pos = 0;
  int seen = 0;
  while ((pos = tok.find(".palette-", pos)) != std::string::npos) {
    size_t open = tok.find('{', pos);
    ASSERT_TRUE(open != std::string::npos);
    size_t close = tok.find('}', open);
    ASSERT_TRUE(close != std::string::npos);
    std::string body = tok.substr(open, close - open);
    // Exactly ONE declaration, and it is --accent. (The value may be a
    // var(--accent-*) reference, so count declarations, not occurrences.)
    size_t d = body.find("--");
    ASSERT_TRUE(d != std::string::npos);
    EXPECT_TRUE(body.compare(d, 9, "--accent:") == 0);
    int decls = 0;
    size_t p = 0;
    while (p < body.size()) {
      size_t semi = body.find(';', p);
      if (semi == std::string::npos) break;
      std::string decl = body.substr(p, semi - p);
      // The first chunk still carries the block's opening brace.
      size_t ns = decl.find_first_not_of(" \t\n\r{");
      if (ns != std::string::npos && decl.compare(ns, 2, "--") == 0) ++decls;
      p = semi + 1;
    }
    EXPECT_EQ(decls, 1);
    ++seen;
    pos = close;
  }
  // 11 palettes. The dark face is not a second rule any more: it is the
  // --accent-* value the rule points at, which the mode block swaps.
  EXPECT_TRUE(seen >= 11);
}

// A theme sets RATIOS, never colours. A hex literal in a theme is what left
// Material with a lavender page under a blue accent ("蓝色主题色得到的结果是
// 紫色") and Modern with surfaces that ignored the colour scheme.
FS_TEST(css_themes_only_set_ratios) {
  static const char* kThemes[] = {"theme-material.css", "theme-modern.css"};
  for (size_t t = 0; t < sizeof(kThemes) / sizeof(kThemes[0]); ++t) {
    std::string s = strip_comments(css(kThemes[t]));
    if (s.empty()) continue;
    // No hex colour literal anywhere in a theme file.
    EXPECT_TRUE(s.find('#') == std::string::npos);
    // The colour knobs it does set are --mix-* percentages.
    size_t pos = 0;
    int mixes = 0;
    while ((pos = s.find("--mix-", pos)) != std::string::npos) {
      size_t colon = s.find(':', pos);
      ASSERT_TRUE(colon != std::string::npos);
      size_t semi = s.find(';', colon);
      ASSERT_TRUE(semi != std::string::npos);
      EXPECT_TRUE(s.find('%', colon) < semi);
      ++mixes;
      pos = semi;
    }
    EXPECT_TRUE(mixes >= 8);
  }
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
  // The wash itself is derived in tokens.css; what a style owns is the RATIO.
  // Modern must keep it at zero so no accent is mixed into --hover at all.
  size_t mix = mod.find("--mix-hover:");
  ASSERT_TRUE(mix != std::string::npos);
  size_t mix_end = mod.find(';', mix);
  ASSERT_TRUE(mix_end != std::string::npos);
  std::string ratio = mod.substr(mix, mix_end - mix);
  EXPECT_TRUE(ratio.find("0%") != std::string::npos);
  // ...and it must not set --hover itself (tokens.css owns the colour).
  EXPECT_TRUE(mod.find("--hover:") == std::string::npos);
  // The process heads have no background at rest, so hover must not add one.
  size_t at = mod.find(".think-head:hover");
  ASSERT_TRUE(at != std::string::npos);
  size_t body_end = mod.find('}', at);
  ASSERT_TRUE(body_end != std::string::npos);
  std::string body = mod.substr(at, body_end - at);
  EXPECT_TRUE(body.find("background") == std::string::npos);
}

// Material's code ground must differ from the page ground: at equal values
// inline code and the JSON body read as plain text with a stray border, which
// is the "Material 代码文字颜色不行" report. The theme no longer sets a code
// colour at all - it raises the ratio, and tokens.css derives the ground.
FS_TEST(css_material_code_has_its_own_ground_and_text) {
  std::string mat = strip_comments(css("theme-material.css"));
  if (mat.empty()) return;
  EXPECT_TRUE(mat.find("--code-text-base") == std::string::npos);
  // Higher than the default 14%: the code ground has to be visibly inset.
  EXPECT_TRUE(mat.find("--mix-code-bg:") != std::string::npos);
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

// Modern renders process as TEXT, so the process body IS most of the screen.
// Forcing --text-dim on it is what made the page read as dark grey on black
// ("Modern 文字对比度太低几乎看不清"). It is now its OWN step of the ramp
// (--text-process: above --text-dim, below --text) and the answer sits one
// notch below full --text, so the two meet in the middle instead of sitting at
// the opposite ends.
FS_TEST(css_modern_process_body_is_body_text) {
  std::string mod = strip_comments(css("theme-modern.css"));
  if (mod.empty()) return;
  size_t at = mod.find(".think-body,");
  ASSERT_TRUE(at != std::string::npos);
  size_t body_end = mod.find('}', at);
  ASSERT_TRUE(body_end != std::string::npos);
  std::string body = mod.substr(at, body_end - at);
  EXPECT_TRUE(body.find("color: var(--text-process)") != std::string::npos);
  EXPECT_TRUE(body.find("color: var(--text-dim)") == std::string::npos);
  // ...and the answer text is a notch below full --text.
  EXPECT_TRUE(mod.find("color: var(--text-body)") != std::string::npos);
  // Both steps are defined in tokens.css, derived from --text / --text-dim.
  std::string tok = strip_comments(css("tokens.css"));
  EXPECT_TRUE(tok.find("--text-body: color-mix(") != std::string::npos);
  EXPECT_TRUE(tok.find("--text-process: color-mix(") != std::string::npos);
  EXPECT_TRUE(declares(tok, "--mix-text-body"));
  EXPECT_TRUE(declares(tok, "--mix-text-process"));
}

// Modern has no boxes, so a caret pinned to the far right of a borderless row
// floats in empty space - and a tiny triangle next to a borderless line reads
// as a stray glyph. The caret is HIDDEN in this style (the row is the fold
// control); the other two keep it on the right.
FS_TEST(css_modern_hides_the_fold_caret) {
  std::string mod = strip_comments(css("theme-modern.css"));
  if (mod.empty()) return;
  size_t at = mod.find(".tb-caret,");
  ASSERT_TRUE(at != std::string::npos);
  size_t body_end = mod.find('}', at);
  ASSERT_TRUE(body_end != std::string::npos);
  std::string body = mod.substr(at, body_end - at);
  EXPECT_TRUE(body.find("display: none") != std::string::npos);
  // base.css still right-aligns it for the framed styles.
  std::string base = strip_comments(css("base.css"));
  EXPECT_TRUE(base.find(".tb-caret { margin-left: auto;") != std::string::npos);
}
