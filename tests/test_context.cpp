// test_context.cpp - agent context & provider adapter
//
// These tests exist because the context is the product: a wrong prefix costs
// money on every single turn (cache miss), and a wrong tool-result shape makes
// the agent loop forever. Both are invisible in a UI smoke test, so they are
// pinned here.
#include <string>
#include <vector>

#include "test_framework.hpp"

#include "agent/agent_context.hpp"
#include "agent/history_builder.hpp"
#include "common/fs_json.hpp"
#include "provider/prompt_adapter.hpp"

using namespace fs;

namespace {

ContextInput make_ctx(ContextLang lang) {
  ContextInput in;
  in.lang = lang;
  in.cwd = "C:/proj";
  in.os = "windows";
  in.shell = "pwsh";
  in.model = "gpt-4o";
  in.permission = "permissive";
  in.tools = Json::array({
      Json{{"name", "read_file"},
           {"description", "read a file"},
           {"parameters", Json{{"type", "object"}}}},
      Json{{"name", "write_file"},
           {"description", "write a file"},
           {"parameters", Json{{"type", "object"}}}},
      Json{{"name", "todo_add"},
           {"description", "add todo"},
           {"parameters", Json{{"type", "object"}}}},
  });
  return in;
}

}  // namespace

// ---------- 前缀里必须显式给出规划与工作流的使用建议 ----------
// 用户明确要求："一定要在全局信息里面给出对规划和工作流等显式的使用建议"。
FS_TEST(context_planning_and_workflow_guidance_present) {
  ContextInput in = make_ctx(ContextLang::kEn);
  std::string sys = AgentContext::build_system(in);
  // Planning advice: when to use it, how to keep it true. The section carries a
  // stable marker the runtime nudge can refer to ("Remember the [RULES] above").
  EXPECT_TRUE(sys.find("[RULES]") != std::string::npos);
  EXPECT_TRUE(sys.find("todo_add") != std::string::npos);
  // 核心概念段（round/step/todo/plan）与“以 plan 驱动轮次”是用户重写后的锚点。
  EXPECT_TRUE(sys.find("Core concepts") != std::string::npos);
  EXPECT_TRUE(sys.find("Drive rounds from the plan") != std::string::npos);
  // 工作流段落已删除（用户要求）：工作流没有实现，提示词里不能再宣传它。
  // 这里只验证它不再出现 —— 之前它一边写着“未实现”一边给模型使用建议。
  EXPECT_TRUE(sys.find("Workflows") == std::string::npos);
  // Subagent advice: the context-cost test, not just "you can spawn".
  EXPECT_TRUE(sys.find("Subagents") != std::string::npos);
  EXPECT_TRUE(sys.find("context cost") != std::string::npos);

  // Chinese variant must carry the same sections (it is the default for zh UI).
  ContextInput zh = make_ctx(ContextLang::kZh);
  std::string zsys = AgentContext::build_system(zh);
  EXPECT_TRUE(zsys.find("规划") != std::string::npos);
  EXPECT_TRUE(zsys.find("工作流") == std::string::npos);
  EXPECT_TRUE(zsys.find("子代理") != std::string::npos);
}

// ---------- 前缀必须稳定（同一输入逐字节相同）----------
FS_TEST(context_prefix_is_deterministic) {
  ContextInput in = make_ctx(ContextLang::kEn);
  std::string a = AgentContext::build_system(in);
  std::string b = AgentContext::build_system(in);
  EXPECT_EQ(a, b);
  // Volatile values must not leak into the prefix: no timestamp, no plan text.
  EXPECT_TRUE(a.find("1970") == std::string::npos);
  EXPECT_TRUE(a.find("<runtime>") == std::string::npos);
}

// ---------- 易变状态放在新用户消息里，且不污染历史 ----------
FS_TEST(context_runtime_block_is_separate) {
  ContextInput in = make_ctx(ContextLang::kEn);
  RuntimeState st;
  st.now_ms = 1700000000000LL;  // 2023-11-14
  st.plan = Json{{"exists", true},
                 {"status", "active"},
                 {"path", ".flashsight/plans/s_x.md"},
                 {"content", "# ship it\n- a\n- b"}};
  st.todos = Json::array({Json{{"id", 1}, {"task", "write test"}, {"done", false}}});
  std::string rt = AgentContext::build_runtime(in, st);
  // The plan is a document: the runtime says it exists / where / its status, and
  // does not dump the body (the model reads it with plan_get).
  EXPECT_TRUE(rt.find("plan document") != std::string::npos);
  EXPECT_TRUE(rt.find("active") != std::string::npos);
  EXPECT_TRUE(rt.find("plans/s_x.md") != std::string::npos);
  EXPECT_TRUE(rt.find("write test") != std::string::npos);
  EXPECT_TRUE(rt.find("2023-11-14") != std::string::npos);
  EXPECT_TRUE(rt.find("1 open") != std::string::npos);
  // A done document says the turn can wrap up.
  RuntimeState done = st;
  done.plan["status"] = "done";
  EXPECT_TRUE(AgentContext::build_runtime(in, done).find("wrap up") != std::string::npos);

  std::string wrapped = AgentContext::wrap_user_turn(rt, "do the thing");
  EXPECT_TRUE(wrapped.find("<runtime>") != std::string::npos);
  EXPECT_TRUE(wrapped.find("do the thing") != std::string::npos);
  // Round trip: the stored text is what the user actually typed.
  EXPECT_EQ(AgentContext::unwrap_user_text(wrapped), std::string("do the thing"));
  // No runtime block -> no wrapper (a plain message stays plain).
  EXPECT_EQ(AgentContext::wrap_user_turn("", "hi"), std::string("hi"));
}

// ---------- 工具索引只列出存在的工具 ----------
FS_TEST(context_tool_index_matches_tools) {
  ContextInput in = make_ctx(ContextLang::kEn);
  std::string sys = AgentContext::build_system(in);
  EXPECT_TRUE(sys.find("read_file:") != std::string::npos);
  EXPECT_TRUE(sys.find("write_file:") != std::string::npos);
  // A tool that is not in the list must not appear in the index.
  EXPECT_TRUE(sys.find("terminal_exec") == std::string::npos);
  // The schemas themselves must NOT be duplicated into the prompt: they are
  // sent through the API's tools parameter, and duplicating them doubles the
  // largest fixed block.
  EXPECT_TRUE(sys.find("\"parameters\"") == std::string::npos);
}

// ---------- 自动模式：ask 不在工具里，并明确告知 ----------
FS_TEST(context_auto_mode_hides_ask) {
  ContextInput in = make_ctx(ContextLang::kEn);
  in.auto_mode = true;
  in.allow_ask = false;
  in.disabled_tools.push_back("ask");
  std::string sys = AgentContext::build_system(in);
  EXPECT_TRUE(sys.find("Auto mode") != std::string::npos);
  EXPECT_TRUE(sys.find("ask is unavailable") != std::string::npos);
  EXPECT_TRUE(sys.find("Disabled (do not call): ask") != std::string::npos);
}

// ---------- 项目约定 / 长期记忆 / 环境 ----------
FS_TEST(context_project_and_env_sections) {
  ContextInput in = make_ctx(ContextLang::kEn);
  in.project_instructions = "Use tabs. Never touch generated/.";
  in.instructions_source = "AGENTS.md";
  in.memory = Json{{"tone", "concise"}};
  in.cli_tools = Json{{"git", "C:/git/git.exe"}};
  in.env_names = Json::array({"NODE_ENV"});
  in.git = Json{{"branch", "main"}, {"dirty", true}};
  std::string sys = AgentContext::build_system(in);
  EXPECT_TRUE(sys.find("Use tabs") != std::string::npos);
  EXPECT_TRUE(sys.find("AGENTS.md") != std::string::npos);
  EXPECT_TRUE(sys.find("C:/git/git.exe") != std::string::npos);
  EXPECT_TRUE(sys.find("NODE_ENV") != std::string::npos);
  // Git state and long-term memory are volatile: they belong in the runtime tail,
  // not the cached prefix (a changed prefix drops the provider's prompt cache).
  EXPECT_TRUE(sys.find("main (dirty)") == std::string::npos);
  EXPECT_TRUE(sys.find("concise") == std::string::npos);
  RuntimeState st;
  std::string rt = AgentContext::build_runtime(in, st);
  EXPECT_TRUE(rt.find("main (dirty)") != std::string::npos);
  EXPECT_TRUE(rt.find("concise") != std::string::npos);
}

// ---------- 子代理上下文：角色/任务，且不要求思考语言 ----------
FS_TEST(context_subagent_role) {
  ContextInput in = make_ctx(ContextLang::kEn);
  in.role = "subagent";
  in.subagent_kind = "local-research";
  in.subagent_task = "find the auth bug";
  std::string sys = AgentContext::build_system(in);
  EXPECT_TRUE(sys.find("subagent") != std::string::npos);
  EXPECT_TRUE(sys.find("find the auth bug") != std::string::npos);
  EXPECT_TRUE(sys.find("return only a summary") != std::string::npos);
}

// ===========================================================================
// provider adapter
// ===========================================================================

// ---------- OpenAI：tool 结果必须是 role:"tool" + tool_call_id ----------
FS_TEST(adapter_openai_tool_result_shape) {
  Json msgs = Json::array({
      Json{{"role", "system"}, {"content", "sys"}},
      Json{{"role", "user"}, {"content", "read a"}},
      Json{{"role", "assistant"},
           {"content", ""},
           {"toolCalls", Json::array({Json{{"id", "c1"},
                                           {"name", "read_file"},
                                           {"args", Json{{"path", "a"}}}}})}},
      Json{{"role", "tool"},
           {"toolCallId", "c1"},
           {"name", "read_file"},
           {"content", "{\"ok\":true}"}},
  });
  prompt::Adapted a = prompt::adapt(ApiKind::kOpenAIChat, msgs, Json::array());
  ASSERT_TRUE(a.messages.is_array());
  EXPECT_EQ((int)a.messages.size(), 4);
  EXPECT_EQ(a.messages[2]["role"].get<std::string>(), std::string("assistant"));
  EXPECT_TRUE(a.messages[2].contains("tool_calls"));
  EXPECT_EQ(a.messages[2]["tool_calls"][0]["id"].get<std::string>(), std::string("c1"));
  // arguments must be a STRING in OpenAI's wire format
  EXPECT_TRUE(a.messages[2]["tool_calls"][0]["function"]["arguments"].is_string());
  EXPECT_EQ(a.messages[3]["role"].get<std::string>(), std::string("tool"));
  EXPECT_EQ(a.messages[3]["tool_call_id"].get<std::string>(), std::string("c1"));
}

// A read_image/screenshot tool result carries an image part. OpenAI Chat cannot
// put an image on a `tool` message, so the adapter must emit a USER content
// block after the tool result; otherwise the model receives only base64 text and
// never sees the picture.
FS_TEST(adapter_openai_tool_image_becomes_user_part) {
  Json parts = Json::array({
      Json{{"type", "text"}, {"text", "{\"path\":\"a.png\"}"}},
      Json{{"type", "image"}, {"dataUri", "data:image/png;base64,AAAA"}},
  });
  Json msgs = Json::array({
      Json{{"role", "user"}, {"content", "see it"}},
      Json{{"role", "assistant"},
           {"content", ""},
           {"toolCalls", Json::array({Json{{"id", "c1"},
                                           {"name", "read_image"},
                                           {"args", Json{{"path", "a.png"}}}}})}},
      Json{{"role", "tool"}, {"toolCallId", "c1"}, {"name", "read_image"},
           {"content", "{\"path\":\"a.png\"}"}, {"parts", parts}},
  });
  prompt::Adapted a = prompt::adapt(ApiKind::kOpenAIChat, msgs, Json::array());
  ASSERT_TRUE(a.messages.is_array());
  bool saw_tool = false, saw_image_user = false;
  for (auto& m : a.messages) {
    if (m.value("role", "") == std::string("tool")) {
      saw_tool = true;
      EXPECT_TRUE(m["content"].is_string());  // never a data URI array here
    }
    if (m.value("role", "") == std::string("user") && m["content"].is_array()) {
      for (auto& b : m["content"]) {
        if (b.value("type", "") == std::string("image_url")) {
          saw_image_user = true;
          EXPECT_EQ(b["image_url"]["url"].get<std::string>(),
                    std::string("data:image/png;base64,AAAA"));
        }
      }
    }
  }
  EXPECT_TRUE(saw_tool);
  EXPECT_TRUE(saw_image_user);

  // Anthropic supports image blocks inside tool_result; keep them there.
  prompt::Adapted an = prompt::adapt(ApiKind::kAnthropic, msgs, Json::array());
  bool an_image = false;
  for (auto& m : an.messages) {
    for (auto& b : m["content"]) {
      if (b.value("type", "") != std::string("tool_result")) continue;
      if (!b["content"].is_array()) continue;
      for (auto& ib : b["content"]) {
        if (ib.value("type", "") == std::string("image")) an_image = true;
      }
    }
  }
  EXPECT_TRUE(an_image);
}

// ---------- Anthropic：tool_use / tool_result blocks + 顶层 system ----------
FS_TEST(adapter_anthropic_blocks) {
  Json msgs = Json::array({
      Json{{"role", "system"}, {"content", "sys"}},
      Json{{"role", "user"}, {"content", "read a"}},
      Json{{"role", "assistant"},
           {"content", "on it"},
           {"toolCalls", Json::array({Json{{"id", "tu_1"},
                                           {"name", "read_file"},
                                           {"args", Json{{"path", "a"}}}}})}},
      Json{{"role", "tool"}, {"toolCallId", "tu_1"}, {"name", "read_file"},
           {"content", "ok"}},
  });
  prompt::Adapted a = prompt::adapt(ApiKind::kAnthropic, msgs, Json::array());
  ASSERT_TRUE(a.system.is_string());
  EXPECT_EQ(a.system.get<std::string>(), std::string("sys"));
  // system must NOT also be a message
  for (auto& m : a.messages) {
    EXPECT_NE(m["role"].get<std::string>(), std::string("system"));
  }
  ASSERT_TRUE(a.messages.size() >= 3);
  bool saw_tool_use = false, saw_tool_result = false;
  for (auto& m : a.messages) {
    for (auto& b : m["content"]) {
      if (b.value("type", "") == "tool_use") {
        saw_tool_use = true;
        EXPECT_EQ(b["input"]["path"].get<std::string>(), std::string("a"));
      }
      if (b.value("type", "") == "tool_result") {
        saw_tool_result = true;
        EXPECT_EQ(b["tool_use_id"].get<std::string>(), std::string("tu_1"));
      }
    }
  }
  EXPECT_TRUE(saw_tool_use);
  EXPECT_TRUE(saw_tool_result);
}

// ---------- Anthropic 的相邻同角色合并 + 首条必须是 user ----------
FS_TEST(adapter_anthropic_repairs_history) {
  Json msgs = Json::array({
      Json{{"role", "system"}, {"content", "sys"}},
      Json{{"role", "user"}, {"content", "first"}},
      Json{{"role", "user"}, {"content", "second"}},
  });
  prompt::Adapted a = prompt::adapt(ApiKind::kAnthropic, msgs, Json::array());
  EXPECT_EQ((int)a.messages.size(), 1);  // merged
  EXPECT_EQ(a.messages[0]["role"].get<std::string>(), std::string("user"));

  // History that starts with an assistant turn gets a neutral lead-in instead
  // of being rejected by the API.
  Json m2 = Json::array({
      Json{{"role", "assistant"}, {"content", "I was saying..."}},
      Json{{"role", "user"}, {"content", "go on"}},
  });
  prompt::Adapted b = prompt::adapt(ApiKind::kAnthropic, m2, Json::array());
  EXPECT_TRUE(b.messages.size() >= 2);
  EXPECT_EQ(b.messages[0]["role"].get<std::string>(), std::string("user"));
}

// ---------- 工具定义：三种形态 ----------
FS_TEST(adapter_tool_definitions) {
  Json tools = Json::array({Json{{"name", "read_file"},
                                 {"description", "read"},
                                 {"parameters", Json{{"type", "object"}}}}});
  Json oa = prompt::adapt_tools(ApiKind::kOpenAIChat, tools);
  EXPECT_EQ(oa[0]["type"].get<std::string>(), std::string("function"));
  EXPECT_TRUE(oa[0].contains("function"));
  Json an = prompt::adapt_tools(ApiKind::kAnthropic, tools);
  EXPECT_TRUE(an[0].contains("input_schema"));
  EXPECT_FALSE(an[0].contains("function"));
  Json ra = prompt::adapt_tools(ApiKind::kOpenAIResponse, tools);
  EXPECT_EQ(ra[0]["name"].get<std::string>(), std::string("read_file"));
  EXPECT_TRUE(ra[0].contains("parameters"));
}

// ---------- tool call 归一化：字符串参数解析失败不能当空对象执行 ----------
FS_TEST(adapter_normalize_tool_call) {
  Json wire = Json::object();
  wire["id"] = "call_9";
  wire["function"] = Json{{"name", "write_file"}, {"arguments", "{\"path\":\"a\"}"}};
  Json n = prompt::normalize_tool_call(wire, "fb");
  EXPECT_EQ(n["id"].get<std::string>(), std::string("call_9"));
  EXPECT_EQ(n["name"].get<std::string>(), std::string("write_file"));
  EXPECT_EQ(n["args"]["path"].get<std::string>(), std::string("a"));
  EXPECT_FALSE(n.contains("argsParseError"));

  Json bad = Json::object();
  bad["id"] = "c2";
  bad["function"] = Json{{"name", "write_file"}, {"arguments", "{not json"}};
  Json nb = prompt::normalize_tool_call(bad, "fb");
  EXPECT_TRUE(nb.contains("argsParseError"));
  EXPECT_TRUE(nb["args"].is_object());
  // missing id gets the fallback so the result can still be matched
  Json noid = Json{{"name", "read_file"}, {"args", Json::object()}};
  EXPECT_EQ(prompt::normalize_tool_call(noid, "fb").value("id", ""), std::string("fb"));
}

// ===========================================================================
// HistoryBuilder
// ===========================================================================

// ---------- 工具结果必须按顺序回到历史里 ----------
FS_TEST(history_replays_tool_results) {
  HistoryBuilder::Options opts;
  opts.system_prefix = "sys";
  HistoryBuilder hb(opts);
  Json full = Json::object();
  Json turns = Json::array();
  turns.push_back(Json{{"role", "user"}, {"promptRaw", "read a.txt"}});
  Json asst = Json::object();
  asst["role"] = "assistant";
  asst["streamSummary"] = "reading";
  asst["toolCalls"] = Json::array({Json{{"id", "c1"},
                                         {"name", "read_file"},
                                         {"args", Json{{"path", "a.txt"}}},
                                         {"ok", true},
                                         {"summary", "3 lines"},
                                         {"detail", "line1\nline2\nline3"}}});
  turns.push_back(asst);
  full["turns"] = turns;
  HistoryResult hr = hb.build_neutral(full);
  // system + user + assistant + tool
  ASSERT_TRUE(hr.messages.size() >= 4);
  EXPECT_EQ(hr.messages[0]["role"].get<std::string>(), std::string("system"));
  EXPECT_EQ(hr.messages[2]["role"].get<std::string>(), std::string("assistant"));
  EXPECT_TRUE(hr.messages[2].contains("toolCalls"));
  EXPECT_EQ(hr.messages[3]["role"].get<std::string>(), std::string("tool"));
  EXPECT_EQ(hr.messages[3]["toolCallId"].get<std::string>(), std::string("c1"));
  EXPECT_TRUE(hr.messages[3]["content"].get<std::string>().find("line2") !=
              std::string::npos);
}

// A tool result is PROJECTED on replay: the fields that let the model continue
// survive, the bulk (a whole file body, an edit's before/after text, a long
// directory listing) does not. This is what keeps a long session's context from
// being dominated by what tools returned earlier.
FS_TEST(history_projects_tool_results_on_replay) {
  // edit_file: keep path/hash and the count of changes, drop before/after text.
  Json edit = Json{{"ok", true},
                   {"path", "src/a.cpp"},
                   {"hash", "abc123"},
                   {"totalLines", 120}};
  edit["changes"] = Json::array({Json{{"start", 4},
                                      {"end", 6},
                                      {"before", std::string(1500, 'x')},
                                      {"after", std::string(1500, 'y')}}});
  std::string p = HistoryBuilder::project_tool_result("edit_file", edit, "");
  EXPECT_TRUE(p.find("src/a.cpp") != std::string::npos);
  EXPECT_TRUE(p.find("abc123") != std::string::npos);
  EXPECT_TRUE(p.find("\"count\":1") != std::string::npos ||
              p.find("\"count\": 1") != std::string::npos);
  EXPECT_TRUE(p.find(std::string(1500, 'x')) == std::string::npos);

  // read_file: keep the identity + a bounded sample of the body.
  Json rd = Json{{"ok", true},
                 {"path", "big.txt"},
                 {"hash", "h1"},
                 {"totalLines", 9000},
                 {"content", std::string(5000, 'a')}};
  std::string pr = HistoryBuilder::project_tool_result("read_file", rd, "");
  EXPECT_TRUE(pr.find("big.txt") != std::string::npos);
  EXPECT_TRUE(pr.find("h1") != std::string::npos);
  EXPECT_TRUE(pr.size() < 2000);  // a 5000-char body must not come back whole

  // A failure keeps its reason.
  Json bad = Json{{"ok", false}, {"error", "file not found"}, {"errCode", "not-found"}};
  std::string pb = HistoryBuilder::project_tool_result("read_file", bad, "");
  EXPECT_TRUE(pb.find("file not found") != std::string::npos);

  // An unknown tool with a plain-text detail still survives (bounded).
  std::string pu = HistoryBuilder::project_tool_result(
      "some_mcp_tool", Json::object(), std::string(3000, 'z'));
  EXPECT_TRUE(pu.find(std::string(3000, 'z')) == std::string::npos);
  EXPECT_TRUE(pu.size() > 10);
}

// Tool ARGUMENTS are replayed too, and a write_file's `content` is the whole
// file. History must carry the intent (path/bytes, edit ranges), not the body.
FS_TEST(history_projects_tool_arguments_on_replay) {
  HistoryBuilder::Options opts;
  opts.system_prefix = "sys";
  HistoryBuilder hb(opts);
  Json turns = Json::array();
  turns.push_back(Json{{"role", "user"}, {"promptRaw", "write it"}});
  Json asst = Json::object();
  asst["role"] = "assistant";
  asst["streamSummary"] = "done";
  asst["toolCalls"] = Json::array({
      Json{{"id", "c1"},
           {"name", "write_file"},
           {"args", Json{{"path", "src/big.cpp"}, {"content", std::string(8000, 'z')}}},
           {"ok", true},
           {"detail", "{\"ok\":true,\"path\":\"src/big.cpp\"}"}},
      Json{{"id", "c2"},
           {"name", "edit_file"},
           {"args", Json{{"path", "src/a.cpp"},
                         {"edits", Json::array({Json{{"start", 3},
                                                     {"end", 4},
                                                     {"newText", std::string(4000, 'q')}}})}}},
           {"ok", true},
           {"detail", "{}"}},
  });
  turns.push_back(asst);
  Json full = Json{{"turns", turns}};
  HistoryResult hr = hb.build_neutral(full);
  ASSERT_TRUE(hr.messages.size() >= 3);
  const Json& calls = hr.messages[2]["toolCalls"];
  ASSERT_TRUE(calls.is_array());
  ASSERT_TRUE(calls.size() == 2);
  std::string all = calls.dump();
  EXPECT_TRUE(all.find(std::string(8000, 'z')) == std::string::npos);
  EXPECT_TRUE(all.find(std::string(4000, 'q')) == std::string::npos);
  EXPECT_TRUE(all.find("src/big.cpp") != std::string::npos);
  EXPECT_TRUE(all.find("src/a.cpp") != std::string::npos);
  EXPECT_TRUE(all.find("\"start\":3") != std::string::npos ||
              all.find("\"start\": 3") != std::string::npos);
}

// The stable system prefix must NOT change when git state changes: a per-turn
// git status in the prefix invalidated the provider's whole prompt cache.
FS_TEST(git_status_is_runtime_not_system_prefix) {
  ContextInput in;
  in.agent_name = "FlashSight";
  in.sid = "s_git";
  in.lang = ContextLang::kZh;
  in.git = Json{{"branch", "main"}, {"dirty", false}};
  std::string sys1 = AgentContext::build_system(in);
  in.git = Json{{"branch", "main"}, {"dirty", true}};
  std::string sys2 = AgentContext::build_system(in);
  EXPECT_EQ(sys1, sys2);  // the cacheable prefix is byte-stable
  RuntimeState st;
  st.now_ms = 0;
  std::string rt = AgentContext::build_runtime(in, st);
  EXPECT_TRUE(rt.find("git: main (dirty)") != std::string::npos);
}

// ---------- 预算裁剪保留最新，而不是丢掉最新的 ----------
// ---------- 不设窗口：所有轮次都回放（token 预算不再是触发器）----------
//
// The old behaviour folded everything beyond `recent_turns` / the token budget,
// which compacted a long session on EVERY turn no matter the water level. The only
// automatic trigger is the water level now; without a context limit and without a
// forced compaction, the whole transcript is replayed.
FS_TEST(history_replays_every_turn_without_a_water_level) {
  HistoryBuilder::Options opts;
  opts.system_prefix = "sys";
  HistoryBuilder hb(opts);
  Json full = Json::object();
  Json turns = Json::array();
  for (int i = 0; i < 6; ++i) {
    Json u = Json::object();
    u["role"] = "user";
    u["promptRaw"] = "question number " + std::to_string(i) +
                     " with enough words to cost tokens";
    turns.push_back(u);
    Json a = Json::object();
    a["role"] = "assistant";
    a["streamSummary"] = "answer " + std::to_string(i);
    turns.push_back(a);
  }
  full["turns"] = turns;
  HistoryResult hr = hb.build_neutral(full);
  EXPECT_FALSE(hr.compressed);   // no water level, no forced compaction
  // Every turn is there - including the oldest, which the budget used to drop.
  std::string all;
  for (auto& m : hr.messages) all += jsonutil::get<std::string>(m, "content", "");
  EXPECT_TRUE(all.find("answer 0") != std::string::npos);
  EXPECT_TRUE(all.find("answer 5") != std::string::npos);
  EXPECT_TRUE(all.find("compacted") == std::string::npos);
}

// ---------- durable compaction: reopen reuses the summary ----------
FS_TEST(compaction_state_replays_summary_and_only_new_turns) {
  Json turns = Json::array();
  for (int i = 0; i < 4; ++i) {
    Json t = Json::object();
    t["role"] = i % 2 == 0 ? "user" : "assistant";
    t["turnId"] = "t" + std::to_string(i);
    if (i % 2 == 0) t["promptRaw"] = "old question " + std::to_string(i);
    else t["streamSummary"] = "old answer " + std::to_string(i);
    turns.push_back(t);
  }
  Json full = Json::object();
  full["turns"] = turns;
  HistoryBuilder::Options first;
  first.system_prefix = "sys";
  first.force_compress = true;
  HistoryResult folded = HistoryBuilder(first).build_neutral(full);
  ASSERT_TRUE(folded.compressed);
  EXPECT_EQ(folded.mode, std::string("full"));
  EXPECT_EQ(folded.compacted_turns, int64_t(4));
  EXPECT_EQ(folded.compacted_turn_id, std::string("t3"));
  EXPECT_FALSE(folded.summary.empty());

  // A later run (new process) sees the same four turns plus one new turn and
  // starts from the persisted summary: only the new turn is replayed verbatim.
  Json later = turns;
  Json neu = Json::object();
  neu["role"] = "user";
  neu["turnId"] = "t4";
  neu["promptRaw"] = "brand new question";
  later.push_back(neu);
  Json full2 = Json::object();
  full2["turns"] = later;
  HistoryBuilder::Options second;
  second.system_prefix = "sys";
  second.prior_summary = folded.summary;
  second.compacted_turns = folded.compacted_turns;
  second.prior_turn_id = folded.compacted_turn_id;
  HistoryResult hr = HistoryBuilder(second).build_neutral(full2);
  EXPECT_FALSE(hr.compressed);
  // system + summary + the one new user turn
  EXPECT_EQ((int)hr.messages.size(), 3);
  std::string all;
  for (auto& m : hr.messages) all += jsonutil::get<std::string>(m, "content", "");
  EXPECT_TRUE(all.find("brand new question") != std::string::npos);
}

// The concrete regression: open at a low water level, send, and the full
// transcript no longer fits the window -> a short view silently replaced the
// earlier summary. With durable state the effective prompt is summary + new
// turns and the short view must NOT trigger.
FS_TEST(compaction_state_prevents_short_view_after_reopen) {
  Json turns = Json::array();
  for (int i = 0; i < 4; ++i) {
    Json t = Json::object();
    t["role"] = i % 2 == 0 ? "user" : "assistant";
    t["turnId"] = "t" + std::to_string(i);
    std::string body(4000, 'x');
    if (i % 2 == 0) t["promptRaw"] = body;
    else t["streamSummary"] = body;
    turns.push_back(t);
  }
  Json full = Json::object();
  full["turns"] = turns;
  HistoryBuilder::Options first;
  first.system_prefix = "sys";
  first.force_compress = true;
  HistoryResult folded = HistoryBuilder(first).build_neutral(full);
  ASSERT_TRUE(folded.compressed);

  Json full2 = Json::object();
  full2["turns"] = turns;
  HistoryBuilder::Options reopened;
  reopened.system_prefix = "sys";
  reopened.context_limit = 2000;      // full transcript is far larger
  reopened.last_prompt_tokens = 100;
  reopened.prior_summary = folded.summary;
  reopened.compacted_turns = folded.compacted_turns;
  reopened.prior_turn_id = folded.compacted_turn_id;
  HistoryResult ok = HistoryBuilder(reopened).build_neutral(full2);
  EXPECT_FALSE(ok.compressed);        // summary fits; no short view
  EXPECT_TRUE(ok.mode.empty());

  // Same window WITHOUT the durable summary: compression rebuilds a summary
  // that fits. This is a FULL compression, not a raw-suffix short view.
  HistoryBuilder::Options bare = reopened;
  bare.prior_summary.clear();
  bare.compacted_turns = 0;
  bare.prior_turn_id.clear();
  HistoryResult compressed = HistoryBuilder(bare).build_neutral(full2);
  EXPECT_TRUE(compressed.compressed);
  EXPECT_EQ(compressed.mode, std::string("full"));
  EXPECT_EQ(compressed.compacted_turns, int64_t(4));
}

// The window decision must use the PROJECTED replay, not the stored turn JSON.
// A terminal result stores the whole output in `detail`; replay replaces it with
// a bounded summary. Counting the raw JSON made a 180k-token session look like
// several hundred thousand and triggered a short view on a window that was not
// full.
FS_TEST(short_view_uses_projected_history_not_raw_turn_json) {
  Json calls = Json::array();
  Json call = Json::object();
  call["name"] = "terminal_exec";
  call["id"] = "c1";
  call["args"] = Json{{"command", "build"}};
  call["detail"] = std::string(200000, 'y');  // stored only; replay truncates
  calls.push_back(call);
  Json turns = Json::array({
      Json{{"role", "user"}, {"turnId", "t0"}, {"promptRaw", "run the build"}},
      Json{{"role", "assistant"},
           {"turnId", "t1"},
           {"streamSummary", "build finished"},
           {"toolCalls", calls}},
  });
  Json full = Json::object();
  full["turns"] = turns;
  HistoryBuilder::Options opts;
  opts.system_prefix = "sys";
  opts.context_limit = 10000;      // projected history fits easily
  opts.last_prompt_tokens = 100;   // the last real request was far below 80%
  HistoryResult hr = HistoryBuilder(opts).build_neutral(full);
  EXPECT_FALSE(hr.compressed);
  EXPECT_TRUE(hr.mode.empty());
}

// Compaction asks the MODEL to summarise the whole session; it does not spend a
// per-turn byte budget. The material must contain the user requirements.
FS_TEST(compaction_uses_model_summary_not_a_per_turn_budget) {
  Json full = Json::object();
  full["turns"] = Json::array({
      Json{{"role", "user"}, {"promptRaw", "LONG TERM: never touch prod"}},
      Json{{"role", "assistant"}, {"streamSummary", "noted"}},
      Json{{"role", "user"}, {"promptRaw", "recent: fix the parser"}},
      Json{{"role", "assistant"}, {"streamSummary", "fixed"}},
  });
  std::string material_seen;
  HistoryBuilder::Options opts;
  opts.system_prefix = "sys";
  opts.force_compress = true;
  opts.model_summarizer = [&material_seen](const std::string& material) {
    material_seen = material;
    return std::string("MODEL-SUMMARY");
  };
  HistoryResult hr = HistoryBuilder(opts).build_neutral(full);
  ASSERT_TRUE(hr.compressed);
  EXPECT_EQ(hr.mode, std::string("full"));
  EXPECT_TRUE(material_seen.find("LONG TERM: never touch prod") != std::string::npos);
  EXPECT_TRUE(material_seen.find("recent: fix the parser") != std::string::npos);
  std::string all;
  for (auto& m : hr.messages) all += jsonutil::get<std::string>(m, "content", "");
  EXPECT_TRUE(all.find("MODEL-SUMMARY") != std::string::npos);
}

// A fork/rollback changes turn ids; a summary bound to the old turns must be
// ignored rather than applied to different content.
FS_TEST(stale_compaction_state_is_ignored) {
  Json turns = Json::array();
  for (int i = 0; i < 3; ++i) {
    Json t = Json::object();
    t["role"] = "user";
    t["turnId"] = "new" + std::to_string(i);
    t["promptRaw"] = "question " + std::to_string(i);
    turns.push_back(t);
  }
  Json full = Json::object();
  full["turns"] = turns;
  HistoryBuilder::Options opts;
  opts.system_prefix = "sys";
  opts.prior_summary = "[Earlier conversation was compacted]\nSTALE";
  opts.compacted_turns = 2;
  opts.prior_turn_id = "old-turn-id";
  HistoryResult hr = HistoryBuilder(opts).build_neutral(full);
  EXPECT_FALSE(hr.compressed);
  std::string all;
  for (auto& m : hr.messages) all += jsonutil::get<std::string>(m, "content", "");
  EXPECT_TRUE(all.find("STALE") == std::string::npos);
  EXPECT_TRUE(all.find("question 0") != std::string::npos);
}

// A short view gets a durable baseline too, otherwise an EXISTING long session
// (no compaction.json yet) regenerates the same lossy short view on every
// reopen. It is reused only while the window is still too small.
FS_TEST(short_view_state_is_reused_until_the_window_grows) {
  Json turns = Json::array();
  for (int i = 0; i < 20; ++i) {
    Json t = Json::object();
    t["role"] = i % 2 == 0 ? "user" : "assistant";
    t["turnId"] = "t" + std::to_string(i);
    std::string body(2000, 'x');
    if (i % 2 == 0) t["promptRaw"] = body;
    else t["streamSummary"] = body;
    turns.push_back(t);
  }
  Json full = Json::object();
  full["turns"] = turns;
  HistoryBuilder::Options tight;
  tight.system_prefix = "sys";
  tight.context_limit = 600;  // even the compressed summary cannot fit
  tight.last_prompt_tokens = 100;
  HistoryResult first = HistoryBuilder(tight).build_neutral(full);
  ASSERT_TRUE(first.compressed);
  EXPECT_EQ(first.mode, std::string("short-view"));
  EXPECT_TRUE(first.compacted_turns > 0);
  // EVERY turn is represented: user inputs + assistant answers, no tool calls.
  EXPECT_EQ(first.compacted_turns, int64_t(20));
  EXPECT_TRUE(first.messages.size() > 2);
  EXPECT_FALSE(first.summary.empty());

  HistoryBuilder::Options reuse = tight;
  reuse.prior_summary = first.summary;
  reuse.compacted_turns = first.compacted_turns;
  reuse.prior_turn_id = first.compacted_turn_id;
  reuse.prior_mode = "short-view";
  HistoryResult again = HistoryBuilder(reuse).build_neutral(full);
  EXPECT_FALSE(again.compressed);
  EXPECT_TRUE(again.messages.size() < 20);

  HistoryBuilder::Options roomy = reuse;
  roomy.context_limit = 100000;  // switched back to a large-window model
  HistoryResult restored = HistoryBuilder(roomy).build_neutral(full);
  EXPECT_FALSE(restored.compressed);
  std::string all;
  for (auto& m : restored.messages) all += jsonutil::get<std::string>(m, "content", "");
  EXPECT_TRUE(all.find(std::string(2000, 'x')) != std::string::npos);
  EXPECT_TRUE(restored.messages.size() > again.messages.size());
}

// Empty auto-continue rounds are stored noise. They must not consume the
// window or dilute the digest; meaningful turns must remain.
FS_TEST(empty_auto_rounds_are_not_replayed) {
  Json turns = Json::array();
  turns.push_back(Json{{"role", "user"}, {"promptRaw", "real question"}});
  turns.push_back(Json{{"role", "assistant"}, {"streamSummary", "real answer"}});
  for (int i = 0; i < 5; ++i) {
    Json u = Json::object();
    u["role"] = "user";
    u["promptRaw"] = "SYSTEM: continue";
    u["autoRound"] = i + 1;
    turns.push_back(u);
    Json a = Json::object();
    a["role"] = "assistant";
    a["streamSummary"] = "";
    a["autoRound"] = i + 1;
    a["toolCalls"] = Json::array();
    turns.push_back(a);
  }
  Json full = Json::object();
  full["turns"] = turns;
  HistoryBuilder::Options opts;
  opts.system_prefix = "sys";
  HistoryResult hr = HistoryBuilder(opts).build_neutral(full);
  std::string all;
  for (auto& m : hr.messages) all += jsonutil::get<std::string>(m, "content", "");
  EXPECT_TRUE(all.find("real answer") != std::string::npos);
  EXPECT_TRUE(all.find("SYSTEM: continue") == std::string::npos);
  EXPECT_TRUE(all.find("real question") != std::string::npos);
}

// ---------- 遗忘 / keyPoints 折叠 ----------
FS_TEST(history_forget_and_keypoints) {
  HistoryBuilder::Options opts;
  opts.system_prefix = "sys";
  // Compaction is now triggered by the WATER LEVEL (or "compact now"), so ask for
  // it explicitly. Every turn folds into the summary (keyPoints surface there);
  // no suffix of raw messages is kept.
  opts.force_compress = true;
  opts.keep_turns = 1;
  HistoryBuilder hb(opts);
  Json turns = Json::array();
  for (int i = 0; i < 4; ++i) {
    Json u = Json::object();
    u["role"] = "user";
    u["promptRaw"] = "q" + std::to_string(i) + " padded with words";
    if (i == 1) u["forgotten"] = true;
    if (i == 0) u["keyPoints"] = Json::array({"point-alpha"});
    turns.push_back(u);
  }
  Json full = Json::object();
  full["turns"] = turns;
  HistoryResult hr = hb.build_neutral(full);
  EXPECT_TRUE(hr.compressed);
  bool has_alpha = false, has_forgotten = false;
  for (auto& m : hr.messages) {
    std::string c = jsonutil::get<std::string>(m, "content", "");
    if (c.find("point-alpha") != std::string::npos) has_alpha = true;
    if (c.find("q1 padded") != std::string::npos) has_forgotten = true;
  }
  EXPECT_TRUE(has_alpha);
  EXPECT_FALSE(has_forgotten);
}

// The main agent must be told it is the SCHEDULER, and the per-call nudge must
// NAME the delegation tool. Both were missing: the identity line said "act on
// the project directly" and the nudge said "do the next item" - which the model
// read as "do it yourself", so complete_step was rarely called.
FS_TEST(context_identity_and_nudge_name_complete_step) {
  ContextInput in = make_ctx(ContextLang::kEn);
  in.allow_subagents = true;
  std::string sys = AgentContext::build_system(in);
  EXPECT_TRUE(sys.find("SCHEDULER") != std::string::npos);
  EXPECT_TRUE(sys.find("Default next action") != std::string::npos);
  ContextInput zh = in;
  zh.lang = ContextLang::kZh;
  std::string zsys = AgentContext::build_system(zh);
  EXPECT_TRUE(zsys.find("调度者") != std::string::npos);
  EXPECT_TRUE(zsys.find("默认动作") != std::string::npos);

  // The volatile nudge is re-sent on every model call; while items are open it
  // must name the tools, not just say "do the next one".
  RuntimeState st;
  st.todos = Json::array({Json{{"id", 1}, {"task", "do it"}, {"done", false}}});
  std::string rt = AgentContext::build_runtime(in, st);
  EXPECT_TRUE(rt.find("complete_step") != std::string::npos);
  EXPECT_TRUE(rt.find("emit_steps") != std::string::npos);

  // A FORK (allow_subagents=false) is told to do the work itself - it must NOT
  // be told to delegate, and its runtime block must not mention the tools.
  ContextInput fork = in;
  fork.allow_subagents = false;
  fork.role = "fork";
  std::string fsys = AgentContext::build_system(fork);
  EXPECT_TRUE(fsys.find("SCHEDULER") == std::string::npos);
  EXPECT_TRUE(fsys.find("Default next action") == std::string::npos);
  std::string frt = AgentContext::build_runtime(fork, st);
  EXPECT_TRUE(frt.find("complete_step") == std::string::npos);
  EXPECT_TRUE(frt.find("emit_steps") == std::string::npos);
}

// ---------- 提示词里调度工具是“第一选择”，不是“可选” ----------
//
// 用户反馈：模型把 research_step / complete_step / emit_steps 当成可选工具，
// 总是不按规范走。根因是措辞：“默认/可以/尽量”被读成“看情况”，而身份行又
// 写着“你直接操作用户的项目”，先于调度规则被读到。
FS_TEST(context_delegation_is_the_first_choice) {
  ContextInput in = make_ctx(ContextLang::kEn);
  in.allow_subagents = true;
  std::string sys = AgentContext::build_system(in);
  // 硬要求：FIRST choice / MUST，而不是 default / can。
  EXPECT_TRUE(sys.find("FIRST choice") != std::string::npos);
  EXPECT_TRUE(sys.find("MUST be delegated") != std::string::npos);
  // 决策顺序写成编号列表（模型对编号步骤遵循率高于散文式并列）。
  EXPECT_TRUE(sys.find("The decision order") != std::string::npos);
  // 身份行不能再暗示“所有活都自己干”——那是模型读到的第一句行为指令。
  EXPECT_TRUE(sys.find("act on the user's project directly") == std::string::npos);
  EXPECT_TRUE(sys.find("Deliver real results") != std::string::npos);

  ContextInput zh = in;
  zh.lang = ContextLang::kZh;
  std::string zsys = AgentContext::build_system(zh);
  EXPECT_TRUE(zsys.find("第一选择") != std::string::npos);
  EXPECT_TRUE(zsys.find("**必须**派给子代理") != std::string::npos);
  EXPECT_TRUE(zsys.find("决策顺序") != std::string::npos);
  EXPECT_TRUE(zsys.find("你直接操作用户的项目") == std::string::npos);
  // zh 身份行必须是中文（它曾经两个分支都输出英文，复制粘贴遗留）。
  EXPECT_TRUE(zsys.find("编程代理") != std::string::npos);
  EXPECT_TRUE(zsys.find("a coding agent running on the") == std::string::npos);
}

// ---------- manual 模式：提示词不能叫模型调被删掉的 research_step ----------
//
// manual 模式（permission=approve）会把 research_step 从工具表里删掉，但
// allow_subagents 仍为 true。提示词里写着“写 todo 前先 research_step”，模型调
// 一次失败，之后就把整段调度规则当成样板文字。
FS_TEST(context_manual_mode_does_not_mention_research_step) {
  ContextInput in = make_ctx(ContextLang::kEn);
  in.allow_subagents = true;
  in.disabled_tools.push_back("research_step");
  std::string sys = AgentContext::build_system(in);
  // The tool is still NAMED once - in "Disabled (do not call): research_step" -
  // but no instruction may tell the model to call it.
  EXPECT_TRUE(sys.find("Call `research_step`") == std::string::npos);
  EXPECT_TRUE(sys.find("research_step (read-only") == std::string::npos);
  EXPECT_TRUE(sys.find("research_step -> todo") == std::string::npos);
  EXPECT_TRUE(sys.find("research_step` is READ-ONLY") == std::string::npos);
  // complete_step / emit_steps 仍然可用，指导不能跟着一起消失。
  EXPECT_TRUE(sys.find("complete_step") != std::string::npos);
  EXPECT_TRUE(sys.find("emit_steps") != std::string::npos);
  EXPECT_TRUE(sys.find("FIRST choice") != std::string::npos);

  RuntimeState st;
  std::string rt = AgentContext::build_runtime(in, st);
  EXPECT_TRUE(rt.find("research_step") == std::string::npos);
  EXPECT_TRUE(rt.find("complete_step") != std::string::npos);
  st.todos = Json::array({Json{{"id", 1}, {"task", "do it"}, {"done", false}}});
  std::string rt2 = AgentContext::build_runtime(in, st);
  EXPECT_TRUE(rt2.find("research_step") == std::string::npos);

  ContextInput zh = in;
  zh.lang = ContextLang::kZh;
  std::string zsys = AgentContext::build_system(zh);
  EXPECT_TRUE(zsys.find("先用 `research_step`") == std::string::npos);
  EXPECT_TRUE(zsys.find("写 todo **之前**先 `research_step`") == std::string::npos);
  EXPECT_TRUE(zsys.find("三个工具的区别") == std::string::npos);
  EXPECT_TRUE(zsys.find("第一选择") != std::string::npos);
}

// ---------- 每轮 nudge 必须点名派活工具 ----------
//
// 这是模型每次调用都会看到的一行；摘要里不含调度，模型就把派活降级成次要规则。
FS_TEST(context_runtime_nudge_names_delegation) {
  ContextInput in = make_ctx(ContextLang::kEn);
  in.allow_subagents = true;
  RuntimeState st;
  std::string rt = AgentContext::build_runtime(in, st);
  EXPECT_TRUE(rt.find("FIRST choice is delegation") != std::string::npos);
  EXPECT_TRUE(rt.find("complete_step") != std::string::npos);
  EXPECT_TRUE(rt.find("emit_steps") != std::string::npos);
  // 一轮开头、还没有 todo 时，正是该调研的时候：nudge 不能只提 todo_add。
  EXPECT_TRUE(rt.find("research_step") != std::string::npos);

  ContextInput zh = in;
  zh.lang = ContextLang::kZh;
  std::string zrt = AgentContext::build_runtime(zh, st);
  EXPECT_TRUE(zrt.find("主会话第一选择是派活") != std::string::npos);
  EXPECT_TRUE(zrt.find("research_step") != std::string::npos);

  // fork 的 runtime 块不能点名它没有的工具。
  ContextInput fork = in;
  fork.allow_subagents = false;
  std::string frt = AgentContext::build_runtime(fork, st);
  EXPECT_TRUE(frt.find("FIRST choice is delegation") == std::string::npos);
  EXPECT_TRUE(frt.find("research_step") == std::string::npos);
}

// ---------- 派活规则只在一处说，且强度只有一种 ----------
//
// 用户反馈：模型依旧不积极调 complete_step / emit_steps，“提示词拼接可能有问题，
// 应该放的集中一点并且上下文不要有矛盾说法”。根因是同一件事被说了四遍，强度还
// 不一样：tool_hint 里是 MUST，决策顺序里是“需求不清楚”，runtime 里是“默认”。
// 模型读到冲突就挑最省事的那条：自己在主会话里把整轮做完。
FS_TEST(context_delegation_rules_are_stated_once) {
  ContextInput in = make_ctx(ContextLang::kEn);
  in.allow_subagents = true;
  std::string sys = AgentContext::build_system(in);
  auto count = [&sys](const std::string& needle) {
    size_t n = 0, p = 0;
    while ((p = sys.find(needle, p)) != std::string::npos) {
      ++n;
      p += needle.size();
    }
    return n;
  };
  // The strength is stated ONCE. Two statements of it with different wording is
  // what the model resolved by doing the work itself.
  EXPECT_EQ(count("FIRST choice"), static_cast<size_t>(1));
  EXPECT_EQ(count("SCHEDULER"), static_cast<size_t>(1));
  EXPECT_EQ(count("decision order"), static_cast<size_t>(1));
  EXPECT_EQ(count("Anti-pattern"), static_cast<size_t>(1));
  EXPECT_EQ(count("Default next action"), static_cast<size_t>(1));
  // The tool index says what a tool IS, never how strongly to use it.
  EXPECT_TRUE(sys.find("MUST call this before writing the todo") == std::string::npos);
  EXPECT_TRUE(sys.find("the FIRST choice after planning") == std::string::npos);
  EXPECT_TRUE(sys.find("the FIRST choice for independent items") == std::string::npos);
  // The rules that used to say "do it with read_file / find_files / terminal"
  // now name the delegation for the main conversation instead, so they no longer
  // contradict the scheduling rule 20 lines below.
  EXPECT_TRUE(sys.find("Investigate before acting") != std::string::npos);
  EXPECT_TRUE(sys.find("research_step") != std::string::npos);

  ContextInput zh = in;
  zh.lang = ContextLang::kZh;
  std::string zsys = AgentContext::build_system(zh);
  auto zcount = [&zsys](const std::string& needle) {
    size_t n = 0, p = 0;
    while ((p = zsys.find(needle, p)) != std::string::npos) {
      ++n;
      p += needle.size();
    }
    return n;
  };
  EXPECT_EQ(zcount("第一选择"), static_cast<size_t>(1));
  EXPECT_EQ(zcount("调度者"), static_cast<size_t>(1));
  EXPECT_EQ(zcount("决策顺序"), static_cast<size_t>(1));
  EXPECT_EQ(zcount("反模式"), static_cast<size_t>(1));
  EXPECT_TRUE(zsys.find("写 todo 之前**必须**先用它调研") == std::string::npos);
}

// ---------- manual 模式：只留只读子代理 ----------
//
// 用户要求：“manual 模式禁用可写子代理，只有只读的能留下来”。之前只删了
// research_step，complete_step / emit_steps（都是可写的）还在工具表里，
// 提示词也还在教模型派活。
FS_TEST(context_manual_mode_keeps_only_read_only_agents) {
  ContextInput in = make_ctx(ContextLang::kEn);
  in.allow_subagents = true;
  in.disabled_tools.push_back("research_step");
  in.disabled_tools.push_back("complete_step");
  in.disabled_tools.push_back("emit_steps");
  std::string sys = AgentContext::build_system(in);
  // No scheduling rule at all: those tools are gone from the tool list.
  EXPECT_TRUE(sys.find("FIRST choice") == std::string::npos);
  EXPECT_TRUE(sys.find("SCHEDULER") == std::string::npos);
  EXPECT_TRUE(sys.find("decision order") == std::string::npos);
  // The read-only preset is still reachable and is named as the alternative.
  EXPECT_TRUE(sys.find("readonly-research") != std::string::npos);

  RuntimeState st;
  std::string rt = AgentContext::build_runtime(in, st);
  EXPECT_TRUE(rt.find("manual mode") != std::string::npos);
  EXPECT_TRUE(rt.find("readonly-research") != std::string::npos);
  EXPECT_TRUE(rt.find("complete_step") == std::string::npos);

  ContextInput zh = in;
  zh.lang = ContextLang::kZh;
  std::string zsys = AgentContext::build_system(zh);
  EXPECT_TRUE(zsys.find("第一选择") == std::string::npos);
  EXPECT_TRUE(zsys.find("调度者") == std::string::npos);
  EXPECT_TRUE(zsys.find("readonly-research") != std::string::npos);
}
