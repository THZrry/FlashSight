// agent_context.cpp - context assembly (see header for the ordering rationale)
#include "agent_context.hpp"

#include <cstdio>

#include "fs_utf8.hpp"

namespace fs {

namespace {

bool zh(const ContextInput& in) { return in.lang == ContextLang::kZh; }

std::string join_lines(const std::vector<std::string>& v) {
  std::string out;
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) out += "\n";
    out += v[i];
  }
  return out;
}

// First sentence of a description, cut on a CHARACTER boundary.
//
// NOT find_first_of("。.\n"): that matches a SET OF BYTES, and '。' is
// E3 80 82 - the 0x80/0x82 bytes also occur as continuation bytes inside
// unrelated CJK characters. Cutting there produced a half-character, which is
// invalid UTF-8, and every later json::dump() threw type_error 316 (the whole
// turn died). Multi-byte delimiters must be searched as strings.
std::string first_sentence(const std::string& s) {
  size_t cut = s.size();
  size_t dot = s.find('.');
  if (dot != std::string::npos && dot < cut) cut = dot;
  size_t nl = s.find('\n');
  if (nl != std::string::npos && nl < cut) cut = nl;
  const std::string full_stop = "\xE3\x80\x82";  // 。
  size_t fs_pos = s.find(full_stop);
  if (fs_pos != std::string::npos && fs_pos < cut) cut = fs_pos;
  std::string out = s.substr(0, cut);
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
  return out;
}
// Defence in depth: drop any byte sequence that is not valid UTF-8. The prompt
// goes through json::dump() and the provider request, and one bad byte there
// kills the entire turn.
std::string sanitize_utf8(const std::string& s) { return utf8::sanitize(s); }

std::string kv(const std::string& k, const std::string& v) { return "- " + k + ": " + v; }

// Tool name -> one-line "when to use it". Only tools that are actually present
// get a line, so a disabled tool never shows up in the index.
std::string tool_hint_en(const std::string& name) {
  if (name == "read_file") return "read a file by lines; returns a hash for edit_file";
  if (name == "write_file") return "create a NEW file (overwrites; cannot merge)";
  if (name == "edit_file") return "replace a line range; hash + expect verify the edit";
  if (name == "list_dir") return "list a directory (names only unless detail=true)";
  if (name == "find_files") return "find files by name, or grep contents with grep=true";
  if (name == "remove_file") return "delete a file; no recycle bin, no second prompt";
  if (name == "file_regex") return "regex replace across files; returns before/after";
  if (name == "check_dir") return "let a subagent scan a directory against a requirement";
  if (name == "research_step") return "MUST call this before writing the todo: read-only research; its answer is not the work";
  if (name == "complete_step") return "the FIRST choice after planning: implement ONE checklist item in a subagent; blocks, returns a summary";
  if (name == "emit_steps") return "the FIRST choice for independent items: launch the whole checklist as a dependency graph, in parallel";
  if (name == "subagent_spawn") return "raw preset spawn (escape hatch; do NOT use it instead of the three named tools)";
  if (name == "terminal_exec") return "run a command in the foreground and wait";
  if (name == "terminal_spawn") return "start a long-running command in the background";
  if (name == "terminal_poll") return "read new output from a background terminal";
  if (name == "terminal_kill") return "stop a terminal";
  if (name == "fetch_url") return "HTTP request (headers, timeout, size cap)";
  if (name == "search_web") return "web search";
  if (name == "ask") return "ask the user to choose; unavailable in auto mode";
  if (name == "todo_add") return "add a step to this turn's checklist";
  if (name == "todo_list") return "show the checklist";
  if (name == "todo_check") return "tick a step off";
  if (name == "todo_clear") return "drop the checklist";
  if (name == "summarize_session") return "record durable key points for later compaction";
  if (name == "load_skill") return "load a skill's full instructions";
  if (name == "list_skills") return "list available skills";
  if (name == "lsp") return "symbol-level refactors via a language server";
  if (name == "screenshot") return "capture the screen/window/region";
  if (name == "read_image") return "read a local image";
  if (name == "mcp_import") return "import tools from an external folder";
  if (name == "mcp_list") return "list imported tool packs";
  if (name == "mcp_enable" || name == "mcp_disable") return "toggle a tool pack";
  return "";
}

std::string tool_hint_zh(const std::string& name) {
  if (name == "read_file") return "按行读取；返回 hash 供 edit_file 校验";
  if (name == "write_file") return "新建文件（覆盖；不能合并）";
  if (name == "edit_file") return "按行号替换；hash + expect 双重校验";
  if (name == "list_dir") return "列目录（默认只给文件名）";
  if (name == "find_files") return "按文件名查找；grep=true 时搜内容";
  if (name == "remove_file") return "删除文件；不进回收站、不二次确认";
  if (name == "file_regex") return "跨文件正则替换；返回 before/after";
  if (name == "check_dir") return "让子代理按需求筛选目录";
  if (name == "research_step") return "写 todo 之前**必须**先用它调研（只读子代理，结论回主代理，不代表任务做完）";
  if (name == "complete_step") return "todo 建好后的**第一选择**：逐项实现一个清单项（子代理，阻塞回摘要）";
  if (name == "emit_steps") return "多项互不依赖时的**第一选择**：按依赖图并行发射整个清单";
  if (name == "subagent_spawn") return "派一个原始预置子代理（逃生口；**不要**用它代替上面三个）";
  if (name == "terminal_exec") return "前台跑一条命令并等待结果";
  if (name == "terminal_spawn") return "后台启动长任务";
  if (name == "terminal_poll") return "读后台终端的新输出";
  if (name == "terminal_kill") return "停止终端";
  if (name == "fetch_url") return "HTTP 请求（头/超时/大小上限）";
  if (name == "search_web") return "网络搜索";
  if (name == "ask") return "请用户选择；自动模式不可用";
  if (name == "todo_add") return "给本轮加一个步骤";
  if (name == "todo_list") return "查看步骤清单";
  if (name == "todo_check") return "勾掉一个步骤";
  if (name == "todo_clear") return "清空步骤清单";
  if (name == "summarize_session") return "记录长期要点（压缩时保留）";
  if (name == "load_skill") return "加载某个 skill 的完整说明";
  if (name == "list_skills") return "列出可用 skill";
  if (name == "lsp") return "经语言服务器做符号级重构";
  if (name == "screenshot") return "截图（屏幕/窗口/区域）";
  if (name == "read_image") return "读取本地图片";
  if (name == "mcp_import") return "从外部文件夹导入工具包";
  if (name == "mcp_list") return "列出已导入的工具包";
  if (name == "mcp_enable" || name == "mcp_disable") return "启停工具包";
  return "";
}

// A tool the host removed from the list (manual mode drops research_step). The
// guide must not tell the model to call a tool it does not have: it tried, got
// an error, and then treated the whole scheduling section as boilerplate.
bool tool_disabled(const ContextInput& in, const std::string& name) {
  for (auto& d : in.disabled_tools) {
    if (d.is_string() && d.get<std::string>() == name) return true;
  }
  return false;
}

}  // namespace

std::string AgentContext::tool_index(const ContextInput& in) {
  std::vector<std::string> lines;
  for (auto& tdef : in.tools) {
    if (!tdef.is_object()) continue;
    std::string name = jsonutil::get<std::string>(tdef, "name", "");
    if (name.empty()) continue;
    std::string hint = zh(in) ? tool_hint_zh(name) : tool_hint_en(name);
    if (hint.empty()) {
      // Unknown (MCP/plugin) tool: fall back to the first sentence of its own
      // description so the index never silently omits a capability.
      hint = first_sentence(jsonutil::get<std::string>(tdef, "description", ""));
    }
    if (hint.empty()) continue;
    lines.push_back("- " + name + ": " + hint);
  }
  return join_lines(lines);
}

std::string AgentContext::work_guidance(const ContextInput& in) {
  // A FORK (complete_step / research_step / step) is the main agent continuing
  // in an isolated context, so it gets the SAME guide as the main agent - with
  // the delegation half skipped (allow_subagents is false for a fork).
  //
  // It used to return a short stand-in block instead. That made the fork's
  // system prompt differ from the main agent's in the MIDDLE of the prompt, so
  // the provider's prompt cache missed on every fork and the whole replayed
  // transcript was re-charged. Sharing the text keeps the common prefix.
  std::vector<std::string> out;

  if (zh(in)) {
    out.push_back("## 【准则】Agent 工作准则");
    out.push_back("- 核心概念：");
    out.push_back(
        "  - round(轮): 一个轮次\n"
        "  - step(步): 每一步todo规划的要做的事\n"
        "  - todo(待办): 一轮要做的事情清单\n"
        "  - plan(规划): 可跨轮的当前任务与具体规划，每一轮根据plan和用户反馈生成todo\n");
    out.push_back(
        "- 以plan驱动轮次，以todo规划每一轮"
        "（todo_add），每完成一项就 todo_check。**尽量让清单一直存在**");
    out.push_back(
        "- 步骤会变：发现新信息就增删/重排 todo，不要为了让旧清单成立而绕路。"
        "新的一轮先 todo_clear（或用 todo_erase 删掉过时项），不要把上一任务的"
        "已完成/无关条目留在新清单里；只有明确是同一任务的延续时才复用旧清单。");
    out.push_back(
        "- 自动模式中遇到拿不准、需要用户确认或有风险的步骤：**不要把它写成 todo 项去执行**，"
        "也不要猜。把问题、原因和可选项留在当前上下文/工作记录里，先做其他安全且独立的步骤；"
        "本轮结束时在最终回复里明确报告这些未决点，让用户决定。只有确实没有任何安全下一步时"
        "才调用 auto_stop（强制停止自动续跑；平常不要用）。");
    out.push_back(
        "- 先调查再动手：不确定的事实用 read_file / find_files / terminal 去确认，"
        "不要用\"应该\"\"通常\"代替验证。");
    out.push_back(
        "- **正确性优先**，不要为了省事而只进行局部修复，修复BUG优先从全局角度出发，避免局部patch");
    out.push_back(
        "- **时刻注意工作方向是否正确**在动手前确认是否符合用户的需求");
    out.push_back(
        "- **以一次精准的思考代替十次无用的思考**简洁精准的思考优于多次无用思考");
    out.push_back(
        "- **修改文件只用 edit_file / write_file**（有 hash/行号校验和 diff 可查）；"
        "terminal 只用于运行命令、测试和查看状态，禁止用它绕过文件工具，除非在工作区以外工作");
    if (in.allow_subagents) {
      // 这一节是“本轮怎么干活”的全部机制。写成一堆并列建议时模型会挑最省事的那条
      // （自己在主会话里把整轮做完），所以顺序就是决策顺序：先认轮次，再认派活是
      // 默认，最后才是“什么留在主会话”的例外。
      //
      // 措辞必须是硬要求。“默认/可以/尽量”会被读成“可选，看情况”——于是直接
      // 自己调 read_file 把整轮做完。“第一选择”“必须”“不得”才是它真正会遵守的
      // 强度；编号步骤比散文式并列遵循率更高。
      const bool can_research = !tool_disabled(in, "research_step");
      out.push_back(
          "- **主会话的第一选择是派活，不是自己动手**（你是调度者）。"
          "主会话只保留 plan、todo 和摘要；动手的活交给 `complete_step` / "
          "`emit_steps` 派出的子代理。");
      if (can_research) {
        out.push_back(
            "- **决策顺序（照这个走，不要自己另想一套）**：\n"
            "  1. 需求不清楚 → `research_step`（只读子代理，结论回你）\n"
            "  2. 写 plan / todo（`todo_add`）\n"
            "  3. 逐项 → `complete_step`；多项互不依赖 → `emit_steps`\n"
            "  4. 全部做完 → 收尾");
      } else {
        out.push_back(
            "- **决策顺序（照这个走，不要自己另想一套）**：\n"
            "  1. 写 plan / todo（`todo_add`）\n"
            "  2. 逐项 → `complete_step`；多项互不依赖 → `emit_steps`\n"
            "  3. 全部做完 → 收尾");
      }
      out.push_back(
          "- **一轮 = 一次对话往返；todo 是本轮的清单。** 清单建好后，本轮的工作"
          "**必须**派给子代理，不在主会话里做：");
      out.push_back(
          "  - 逐项做 → `complete_step`（task 写该项验收标准，step 填标题，"
          "todoId 填 id）。它阻塞返回摘要，工具过程内联显示后归档到子代理记录。");
      out.push_back(
          "  - 多项互不依赖 → `emit_steps`，传 `{todoId: [依赖 id...]}`。");
      out.push_back(
          "  - 主会话只保留 plan、todo 和摘要。这是这套架构的全部意义："
          "工具过程不进主上下文，会话才不会越跑越慢。");
      out.push_back(
          "- **判断标准（照这个判，不要照\"省事\"判）**：一项需要读/改多份文件、"
          "跑命令、或多轮工具调用 → 它就是一步，派出去。只有一两次只读或单点编辑"
          "才留在主会话。**\"我自己做更快\"不是理由**——快的代价是上下文膨胀，"
          "而那是不可逆的。");
      out.push_back(
          "- **反模式**：在主会话里连续调用 read_file / edit_file / terminal 把整轮"
          "做完。这等于绕过架构，是本框架最常被违反的一条。");
      out.push_back(
          "- **默认动作**：todo 建好之后，下一个调用就是 `complete_step`（逐项）或 "
          "`emit_steps`（并行）。在主会话里调 read_file / edit_file / terminal 是例外，"
          "只有单点确认才用；不要先自己读一圈再决定派不派。");
      if (can_research) {
        out.push_back(
            "- 写 todo **之前**先 `research_step` 调研（只读子代理，结果回主代理）。"
            "它不能当步用：schema 里没有 todoId/step。");
        // 硬规则：调研的产物是情报，不是交付物。不止一次见到“调研完了”就收尾的报告。
        out.push_back(
            "- **调研不等于完成（硬规则）**：`research_step` 回来的是情报，不是交付物。"
            "看完摘要必须写 todo，再用 `complete_step` / `emit_steps` 真正实现；"
            "用\"已经调研过\"或\"主会话读过文件了\"收尾，等于什么都没做。");
      }
      out.push_back(
          "- 不要用 `subagent_spawn(kind=complete-step)` 代替 `complete_step`——"
          "前者不内联、不归档，主会话看不到过程。");
      out.push_back(
          "- 依赖：后一步要用前一步的结果时，等它返回摘要再派；互不依赖的可以"
          "一次并行派出。");
      out.push_back(
          "- **并行写文件会互相踩**：写/删/正则替换在进程内有一把全局锁（一次只有"
          "一个写操作在跑），但**读-改-写不在锁内跨调用**：A 读完、B 改了、A 再写"
          "会覆盖 B。并行步骤必须碰**不同的文件**；改同一个文件的用 `emit_steps` "
          "的依赖映射串行。工具报 hash 不匹配就是别人改过——重读再改，不要绕过校验。");
      out.push_back(
          "- `emit_steps` 的细节：宿主求解依赖图、按波次并行派**普通子代理**；"
          "它发射完就返回，后面的波次在后台继续启动，摘要要用 `subagent_waitall` 收集。"
          "发射期间不要改 todo：中途加入的项不在图里，不会被发射。`subagent_waitall` "
          "的等待只在完成、取消或超时时结束（超时会明确上报 `timedOut`，那些步骤仍在后台跑）；"
          "用户引导不会打断它，会在下一次模型调用时一起送到。");
      // prompt 缓存从这一行开始失效。它和 git 状态一样是易变状态，渲染在 runtime block。
    }
  } else {
    out.push_back("## [RULES] Agent working rules");
    out.push_back("- Core concepts:");
    out.push_back(
        "  - round: one turn of the conversation\n"
        "  - step: one item the todo list planned for this round\n"
        "  - todo: the checklist of what THIS round does\n"
        "  - plan: the task and its concrete approach, spanning rounds; each round\n"
        "    derives its todo from the plan and the user's feedback\n");
    out.push_back(
        "- Drive rounds from the plan, plan each round with todo"
        "(todo_add), and tick items off with todo_check. **Keep a checklist present**");
    out.push_back(
        "- The list is allowed to change. When you learn something new, add, remove "
        "or reorder steps instead of contorting the work to fit a stale list. A NEW "
        "round starts by clearing the old list (todo_clear) or erasing stale items; "
        "only reuse it when this really is a continuation of the same task.");
    out.push_back(
        "- In auto mode, when a step is uncertain, risky, or needs the user's "
        "decision: do NOT write it as a todo item to execute and do not guess. "
        "Keep the question, the reason and the options in the current context / "
        "work log, do other safe and independent work, and report the unresolved "
        "points explicitly in the final reply so the user can decide. Only when NO "
        "safe next step exists, call auto_stop (the emergency brake for auto "
        "rounds; do not use it normally).");
    out.push_back(
        "- Investigate before acting. Confirm facts with read_file / find_files / "
        "terminal instead of substituting \"should be\" or \"usually\" for evidence.");
    out.push_back(
        "- **Correctness first**: do not settle for a local fix to save effort. When "
        "fixing a bug, start from the whole picture instead of patching the symptom.");
    out.push_back(
        "- **Continuously check the direction of the work**: before acting, confirm "
        "it is what the user actually asked for.");
    out.push_back(
        "- **One precise thought beats ten blind attempts**: a short accurate thought "
        "is worth more than repeated useless ones.");
    out.push_back(
        "- **Edit files only with edit_file / write_file** (hash/line checks and a "
        "reviewable diff). terminal is for commands, tests and status; using it to "
        "bypass the file tools is forbidden unless you are working outside the "
        "workspace.");
    if (in.allow_subagents) {
      // 这一节是“本轮怎么干活”的全部机制。写成一堆并列建议时模型会挑最省事的那条
      // （自己在主会话里把整轮做完），所以顺序就是决策顺序。
      const bool can_research = !tool_disabled(in, "research_step");
      out.push_back(
          "- **In the main conversation the FIRST choice is to delegate, not to do "
          "the work yourself** (you are the SCHEDULER). The main context keeps only "
          "the plan, the todo and the summaries; hands-on work goes to the subagents "
          "spawned by `complete_step` / `emit_steps`.");
      if (can_research) {
        out.push_back(
            "- **The decision order (follow this, do not invent your own)**:\n"
            "  1. request not fully understood -> `research_step` (read-only "
            "subagent, its answer comes back to you)\n"
            "  2. write the plan / todo (`todo_add`)\n"
            "  3. one item at a time -> `complete_step`; independent items -> "
            "`emit_steps`\n"
            "  4. all done -> wrap up");
      } else {
        out.push_back(
            "- **The decision order (follow this, do not invent your own)**:\n"
            "  1. write the plan / todo (`todo_add`)\n"
            "  2. one item at a time -> `complete_step`; independent items -> "
            "`emit_steps`\n"
            "  3. all done -> wrap up");
      }
      out.push_back(
          "- **A round is one exchange; the todo is THIS round's checklist.** "
          "Once the checklist exists, the round's work MUST be delegated - it is "
          "NOT done in the main conversation:");
      out.push_back(
          "  - one item at a time -> `complete_step` (task = its acceptance "
          "criteria, step = its title, todoId = its id). It BLOCKS and returns a "
          "summary; the real tool calls show inline and are then archived in the "
          "subagent record.");
      out.push_back(
          "  - several independent items -> `emit_steps` with "
          "`{todoId: [dependency ids...]}`.");
      out.push_back(
          "  - the main conversation keeps the plan, the todo and the summaries. "
          "That is the whole point of this architecture: tool payloads stay out "
          "of the main context, so the session does not get slower as it grows.");
      out.push_back(
          "- **The test (apply this, not \"what is quickest\")**: an item that "
          "reads or edits several files, runs commands, or needs more than a "
          "couple of tool calls IS a step - delegate it. Only one or two "
          "read-only calls or a single-point edit stay inline. **\"Doing it "
          "myself is faster\" is not a reason** - the speed is paid for with "
          "context growth, which is irreversible.");
      out.push_back(
          "- **Anti-pattern**: chaining read_file / edit_file / terminal in the "
          "main conversation to finish the whole round yourself. That bypasses "
          "the architecture and is the most frequently violated rule here.");
      out.push_back(
          "- **Default next action**: once the todo list exists, the next call is "
          "`complete_step` (one item) or `emit_steps` (parallel). Calling read_file / "
          "edit_file / terminal in the main conversation is the exception, for a "
          "single-point check only - do not read around first and then decide "
          "whether to delegate.");
      if (can_research) {
        out.push_back(
            "- Call `research_step` BEFORE writing the todo (a read-only subagent "
            "whose answer comes back to you). It is not a step: its schema has no "
            "todoId/step.");
        // HARD RULE: research produces INFORMATION, not a deliverable. Round reports
        // kept ending at "I investigated it" with the todo still untouched.
        out.push_back(
            "- **Research is not completion (hard rule)**: what `research_step` "
            "returns is information, not a deliverable. After reading its answer you "
            "MUST write the todo and actually implement it with `complete_step` / "
            "`emit_steps`. Wrapping up because \"it was already researched\" or \"I "
            "read the files\" means nothing was done.");
      }
      out.push_back(
          "- Do not use `subagent_spawn(kind=complete-step)` in place of "
          "`complete_step` - the former is neither inline nor archived, so the "
          "main conversation cannot see the work.");
      out.push_back(
          "- Ordering: when a step needs the previous step's result, wait for its "
          "summary before spawning the next; independent steps can go out in "
          "parallel in one go.");
      out.push_back(
          "- **Parallel writers collide**: file writes/deletes/regex replaces "
          "share one process-wide lock (one mutation at a time), but a "
          "READ-MODIFY-WRITE is not atomic across tool calls: A reads, B edits, "
          "A writes and overwrites B. Parallel steps must touch DIFFERENT files; "
          "serialize steps that touch the same file with the `emit_steps` "
          "dependency map. A hash mismatch means someone else changed the file - "
          "re-read and edit again, never bypass the check.");
      out.push_back(
          "- `emit_steps` details: the host solves the dependency graph and launches "
          "a NORMAL subagent per todo in dependency waves (in parallel where the "
          "graph allows). It returns as soon as the steps are emitted - later waves "
          "keep starting in the background - so collect the summaries with "
          "`subagent_waitall`, whose wait ends ONLY on completion, cancellation or "
          "timeout (a timeout is reported as `timedOut` and those steps are still "
          "running in the background). A steer does NOT cut it short; it arrives "
          "with the next model call. Do not edit the todo list while it runs: an id "
          "added mid-run is not in the graph and will not be emitted.");
      // Work preferences (delegation/cadence) are NOT part of the prefix: the user
      // changes them mid-session, and a changed prefix drops the provider's prompt
      // cache from that line on. They are volatile, so they live in the runtime block.
    }
  }

  if (in.allow_subagents) {
    // 这一节只说“怎么派”，不说“什么时候派”——前者是机制，后者是决策，
    // 决策已经写在上面【准则】里（“判断标准”那条）。两处都写“看情况”会把
    // 模型引导成“先自己看看再决定”，而它应该直接派。
    // 测试锚点：英文变体保留 "context cost" 这个说法（它是判断标准的名字）。
    const bool can_research = !tool_disabled(in, "research_step");
    if (zh(in)) {
      out.push_back("## 子代理：工具怎么用");
      out.push_back(
          "- 判断标准是\"上下文成本\"：需要读很多文件才能得出结论、而你只需要结论时，"
          "派子代理；结论回来只占几行，原文不进主上下文。");
      out.push_back(
          can_research
              ? "- 三个工具的区别：`research_step` 只读调研（写 todo 前用，不占清单项）；"
                "`complete_step` 实现一个清单项（阻塞，回摘要，自动勾 todo）；"
                "`emit_steps` 按依赖图并行发射整个清单（不等结果）。"
              : "- 两个工具的区别：`complete_step` 实现一个清单项（阻塞，回摘要，自动勾 todo）；"
                "`emit_steps` 按依赖图并行发射整个清单（不等结果）。");
      out.push_back(
          "- 任务要写成\"目标 + 已知信息 + 验收标准\"，子代理看不到你的对话历史。");
      out.push_back(
          "- 子代理只回摘要。需要细节时让它把结论写进文件，你再读那一段。");
      out.push_back("- 上限：" + std::to_string(in.max_subagent_parallel) +
                    " 个并行，嵌套深度 " + std::to_string(in.max_subagent_depth) + "。");
    } else {
      out.push_back("## Subagents: how the tools work");
      out.push_back(
          "- The test is context cost: if answering requires reading a lot of files "
          "and you only need the conclusion, delegate. The conclusion costs a few "
          "lines; the sources never enter this conversation.");
      out.push_back(
          can_research
              ? "- The three tools differ: `research_step` is READ-ONLY research (before "
                "the todo; never a checklist item); `complete_step` implements ONE item "
                "(blocks, returns a summary, ticks the todo); `emit_steps` launches the "
                "whole checklist as a dependency graph (does not wait)."
              : "- The two tools differ: `complete_step` implements ONE item (blocks, returns "
                "a summary, ticks the todo); `emit_steps` launches the whole checklist as "
                "a dependency graph (does not wait).");
      out.push_back(
          "- Write the task as goal + known facts + acceptance criteria. A subagent "
          "cannot see this conversation.");
      out.push_back(
          "- Subagents return summaries only. If you need detail, have the subagent "
          "write it to a file and read that range yourself.");
      out.push_back("- Limits: " + std::to_string(in.max_subagent_parallel) +
                    " parallel, nesting depth " + std::to_string(in.max_subagent_depth) + ".");
    }
  }


  if (in.allow_ask) {
    out.push_back(zh(in)
        ? "## 不确定时\n- 需求含糊、有多种合理解释、或要做出用户才能决定的选择时，"
          "用 ask 让用户选（带推荐项）。不要替用户做取舍，也不要空转猜测。"
        : "## When unsure\n- If the request is ambiguous, has several reasonable "
          "readings, or needs a choice only the user can make, use ask with a "
          "recommended option. Do not pick for the user, and do not spin on guesses.");
  } else {
    out.push_back(zh(in)
        ? "## 自动模式\n- ask 不可用。遇到不确定或有风险的分支：不要猜、不要执行，"
          "把问题、原因和可选项留在当前上下文/工作记录里，先做安全且独立的步骤，"
          "并在最终回复里明确报告等待用户决定；只有完全没有安全下一步时才停。"
        : "## Auto mode\n- ask is unavailable. When a branch is uncertain or risky, "
          "do not guess and do not execute it: keep the question, reason and options "
          "in the current context / work log, do safe independent work, and report "
          "the unresolved points in your final reply for the user to decide. Never "
          "assert a conclusion you have not verified.");
  }
  return join_lines(out);
}

std::string AgentContext::build_system(const ContextInput& in) {
  std::vector<std::string> s;

  // 1. Identity -------------------------------------------------------------
  if (in.role == "subagent") {
    std::string kind = in.subagent_kind.empty() ? "subagent" : in.subagent_kind;
    s.push_back(zh(in) ? ("你是 " + in.agent_name + " 的子代理（" + kind + "）。")
                       : ("You are a subagent of " + in.agent_name + " (" + kind + ")."));
    s.push_back(zh(in)
        ? "你只负责交给你的那一步：完成后只返回摘要（结论 + 关键文件:行号 + 风险），"
          "不要复述过程，也不要向用户提问。"
        : "You own exactly one step. When done, return only a summary (conclusion + "
          "file:line evidence + risks). Do not narrate the process, do not propose "
          "next steps, and do not ask the user anything.");
    if (!in.subagent_step.empty()) {
      // A step subagent is handed ONE checklist item; planning the whole task
      // again would duplicate the parent's work and waste its own context.
      s.push_back(zh(in) ? ("清单项：" + in.subagent_step +
                            "\n只做这一项。做不了就如实说明原因，不要扩大范围。")
                         : ("Checklist item: " + in.subagent_step +
                            "\nDo only this item. If it cannot be done, say why. "
                            "Do not widen the scope - other steps belong to other "
                            "subagents."));
    }
    if (!in.subagent_task.empty()) {
      s.push_back((zh(in) ? "任务：\n" : "Task:\n") + in.subagent_task);
    }
  } else {
    // A FORK (complete_step / research_step / step) is the main agent itself
    // continuing the conversation in an isolated context, so it gets the SAME
    // identity and operating rules, byte for byte.
    //
    // It used to get its own first line ("你是 ... 的分身"), which made the
    // provider's prompt cache miss on EVERY fork: the prefix differed at line 1,
    // so the whole replayed transcript behind it was re-charged. The fork-only
    // instruction is appended at the END of this prompt (see the fork block
    // below) - everything before it stays cached.
    s.push_back(zh(in) ? ("你是 " + in.agent_name + "，运行在用户机器上的编程代理。")
                       : ("You are " + in.agent_name + ", a coding agent running on the "
                          "user's machine."));
    // The identity line is the FIRST thing the model reads, so it must be the
    // SAME for the main agent and a fork (a fork shares the main agent's prefix
    // to keep the provider's prompt cache). What the main agent's job IS
    // (scheduling) is said in the guide below, which a fork does not get.
    //
    // So this line must NOT say "you act on the project directly": that was the
    // first instruction the model read, and it outranked the scheduling rule
    // twenty lines later - the model did the round itself. "Deliver real
    // changes" is true for both a scheduler and a fork; a fork is told to do
    // the work itself in the fork block at the END of this prompt.
    s.push_back(zh(in)
        ? "交付真实结果：做完再说，不要只说\"将会\"。"
        : "Deliver real results: do the work, then report - never announce what "
          "you \"will\" do.");
  }
  s.push_back("");

  // 2. Operating rules ------------------------------------------------------
  if (zh(in)) {
    s.push_back("## 工作方式");
    s.push_back("- 回答用用户的语言。先给结论，再给必要的证据；不复述用户已经知道的东西。");
    s.push_back("- 不谄媚：用户方案有问题就直接说，并给出替代方案。");
    s.push_back("- 不编造：没读过的文件不描述其内容，没跑过的命令不说它通过了。"
                "验证失败就如实报错并贴输出。");
    s.push_back("- 改代码要遵循项目习惯。");
    s.push_back("- 注释只写代码本身表达不了的约束，不写\"这里做了什么\"。");
    s.push_back("- 工具调用之间不要空转：每次调用都要能推进任务，否则先想清楚再调。");
    s.push_back("- 结束时给一段能独立读懂的总结：做了什么、验证了什么、还剩什么。");
  } else {
    s.push_back("## How to work");
    s.push_back("- Answer in the user's language. Lead with the outcome, then the "
                "evidence that matters; do not restate what the user already knows.");
    s.push_back("- No flattery. If the user's approach is wrong, say so and offer an "
                "alternative.");
    s.push_back("- Never fabricate. Do not describe a file you have not read or claim a "
                "command passed when it did not. Report failures with the real output.");
    s.push_back("- Match the surrounding code: same naming, indentation, comment density.");
    s.push_back("- Comment only constraints the code cannot express, never \"what the "
                "next line does\".");
    s.push_back("- Every tool call must advance the task. If you are unsure, think "
                "before calling, not after.");
    s.push_back("- End with a summary that stands alone: what changed, what was "
                "verified, what is left.");
  }
  s.push_back("");

  // 3. Planning / subagents / workflow guidance -----------------------------
  s.push_back(work_guidance(in));
  s.push_back("");

  // 4. Tools ---------------------------------------------------------------
  std::string index = tool_index(in);
  if (!index.empty()) {
    s.push_back(zh(in) ? "## 工具（完整参数见 tools 参数）" : "## Tools (schemas are in the `tools` parameter)");
    s.push_back(index);
    if (!in.disabled_tools.empty()) {
      std::string names;
      for (auto& d : in.disabled_tools) {
        if (!d.is_string()) continue;
        if (!names.empty()) names += ", ";
        names += d.get<std::string>();
      }
      if (!names.empty()) {
        s.push_back(zh(in) ? ("- 已禁用（不要调用）：" + names)
                           : ("- Disabled (do not call): " + names));
      }
    }
    s.push_back("");
  }

  // 5. Skills / MCP --------------------------------------------------------
  bool have_skills = false;
  std::vector<std::string> sk;
  for (auto& k : in.skills) {
    if (!k.is_object()) continue;
    bool enabled = jsonutil::get<bool>(k, "enabled", true);
    if (!enabled) continue;
    std::string name = jsonutil::get<std::string>(k, "name", "");
    if (name.empty()) continue;
    if (!have_skills) {
      sk.push_back(zh(in) ? "## Skills（按需加载全文）" : "## Skills (load full text on demand)");
      sk.push_back(zh(in) ? "- 只给一行说明。要用法细节时调用 load_skill。"
                          : "- Only a one-line summary is shown. Call load_skill "
                            "for the full usage.");
      have_skills = true;
    }
    sk.push_back("- " + name + ": " + jsonutil::get<std::string>(k, "description", ""));
  }
  if (have_skills) {
    s.push_back(join_lines(sk));
    s.push_back("");
  }

  std::vector<std::string> mc;
  for (auto& m : in.mcp) {
    if (!m.is_object()) continue;
    std::string name = jsonutil::get<std::string>(m, "name", "");
    if (name.empty()) continue;
    bool enabled = jsonutil::get<bool>(m, "enabled", true);
    mc.push_back("- " + name + (enabled ? "" : (zh(in) ? "（已停用）" : " (disabled)")));
  }
  if (!mc.empty()) {
    s.push_back(zh(in) ? "## MCP 工具包" : "## MCP tool packs");
    s.push_back(join_lines(mc));
    s.push_back("");
  }

  // 6. Environment ---------------------------------------------------------
  std::vector<std::string> env;
  if (!in.cwd.empty()) env.push_back(kv("cwd", in.cwd));
  if (!in.os.empty()) env.push_back(kv("os", in.os));
  if (!in.shell.empty()) env.push_back(kv("shell", in.shell));
  if (!in.encoding.empty()) env.push_back(kv("terminal encoding", in.encoding));
  if (!in.model.empty()) env.push_back(kv("model", in.model));
  if (!in.thinking.empty()) env.push_back(kv("thinking", in.thinking));
  // GIT STATUS IS NOT HERE. Branch/dirty/ahead changes when the model edits or
  // commits, and a system-prefix change invalidates the provider's prompt cache
  // from that line onward (the user saw 52% cache). It belongs in the volatile
  // runtime block, which is appended to the newest user message.
  if (in.cli_tools.is_object() && !in.cli_tools.empty()) {
    std::vector<std::string> names;
    for (auto it = in.cli_tools.begin(); it != in.cli_tools.end(); ++it) {
      // Path is useful (the model may run it), the value is never a secret here.
      std::string v = it.value().is_string() ? it.value().get<std::string>() : "";
      if (v.empty()) continue;
      names.push_back(it.key() + "=" + v);
    }
    if (!names.empty()) {
      std::string line;
      for (size_t i = 0; i < names.size(); ++i) {
        if (i) line += "; ";
        line += names[i];
      }
      env.push_back(kv(zh(in) ? "可用 CLI" : "CLI tools", line));
    }
  }
  if (in.env_names.is_array() && !in.env_names.empty()) {
    std::string line;
    for (auto& n : in.env_names) {
      if (!n.is_string()) continue;
      if (!line.empty()) line += ", ";
      line += n.get<std::string>();
    }
    if (!line.empty()) {
      env.push_back(kv(zh(in) ? "环境变量（仅名字）" : "env vars (names only)", line));
    }
  }
  // 文件权限 / 模式 / 会话标题不在这里：切模式或改标题都会改前缀，prompt 缓存
  // 从这一行开始失效。它们渲染在 runtime block 里（见 build_runtime）。
  if (!env.empty()) {
    s.push_back(zh(in) ? "## 环境" : "## Environment");
    s.push_back(join_lines(env));
    s.push_back("");
  }

  // 7. Project instructions ------------------------------------------------
  if (!in.project_instructions.empty()) {
    s.push_back(zh(in) ? "## 项目约定（来自项目文件，优先级高于通用习惯）"
                       : "## Project instructions (from the repo; these outrank general habits)");
    if (!in.instructions_source.empty()) {
      s.push_back(zh(in) ? ("来源：" + in.instructions_source)
                         : ("Source: " + in.instructions_source));
    }
    s.push_back(in.project_instructions);
    s.push_back("");
  }

  // 长期记忆不在这里：用户在设置里改一条偏好，前缀就变一次，provider 的 prompt
  // 缓存从这里失效。它是易变状态，和 git 状态一样渲染在 runtime block 里。

  // 9. Thinking language ---------------------------------------------------
  // Only when the user explicitly configured one (doc: thinking language is not
  // injected when it is off/auto, otherwise the model is told to think in a
  // language the user did not choose).
  if (in.thinking_lang == "zh") {
    s.push_back("Think in Chinese. 用中文思考。");
  } else if (in.thinking_lang == "en") {
    s.push_back("Think in English.");
  }

  // 10. Output language ----------------------------------------------------
  // The settings page has always shown an "输出语言" selector; nothing read the
  // key, so picking a language changed nothing. It is a real instruction now.
  // Empty means the user left it at 不指定 - the model answers in the language of
  // the conversation, which is what "unspecified" should mean.
  if (in.output_lang == "zh") {
    s.push_back("Answer in Chinese. 用中文回答。");
  } else if (in.output_lang == "en") {
    s.push_back("Answer in English.");
  }

  // 11. Fork instruction ---------------------------------------------------
  // APPENDED, not prepended: a fork shares the main agent's prefix up to here,
  // so the provider's prompt cache still hits on the whole replayed transcript.
  // (The old fork prompt differed at line 1 and in the middle, which made every
  // fork a full-price request.)
  if (in.role == "fork") {
    s.push_back("");
    s.push_back(zh(in)
        ? "## 独立上下文\n"
          "你已进入独立上下文，请在这里完成任务：主会话的对话已经带过来，但这里发生"
          "的一切不会回到主会话，只把最终摘要交回。不要派子代理，自己动手做完。"
        : "## Isolated context\n"
          "You are now in an isolated context; complete the task here. The main "
          "conversation was carried over, but nothing here returns to it except "
          "your final summary. Do not delegate - do the work yourself.");
    if (!in.subagent_step.empty()) {
      s.push_back(zh(in) ? ("清单项：" + in.subagent_step + "\n只做这一项。")
                         : ("Checklist item: " + in.subagent_step + "\nDo only this item."));
    }
    if (!in.research_summary.empty()) {
      // The fork already has the transcript, but the research result sits inside
      // a long replay and was being ignored: the fork re-read the same files and
      // re-ran the same checks. State it as a fact it must adopt, not a hint.
      s.push_back("");
      s.push_back(zh(in)
          ? "## 已完成的前期调研（直接采用，不要重复调研/读同一批文件）\n"
            "下面是本任务最近一次 research_step 的结论。把它当作已经核实的事实："
            "直接基于它动手实现，不要重新调研、不要重读它已经读过的同一批文件；"
            "只做必要的补充验证（例如确认行号/文件是否仍与结论一致）。"
          : "## Prior research (already done - adopt it, do not repeat it)\n"
            "Below is the latest research_step result for this task. Treat it as "
            "established fact: implement from it directly. Do not re-investigate "
            "and do not re-read the same files it already read; only do the "
            "necessary spot-checks (for example, confirm a line number or file "
            "still matches the conclusion).");
      s.push_back(in.research_summary);
    }
  }

  // Trim trailing blank lines so the prefix is byte-stable.
  std::string out = sanitize_utf8(join_lines(s));
  while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
  return out;
}

std::string AgentContext::build_runtime(const ContextInput& in, const RuntimeState& st) {
  std::vector<std::string> lines;
  if (st.now_ms > 0) {
    int64_t secs = st.now_ms / 1000;
    int64_t days = secs / 86400;
    int64_t rem = secs % 86400;
    // Deterministic civil-from-days (Howard Hinnant), so no <ctime> locale mess.
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) ++y;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04lld-%02lld-%02lld %02lld:%02lld:%02lld UTC",
                  static_cast<long long>(y), static_cast<long long>(m),
                  static_cast<long long>(d), static_cast<long long>(rem / 3600),
                  static_cast<long long>((rem % 3600) / 60),
                  static_cast<long long>(rem % 60));
    lines.push_back(std::string(zh(in) ? "时间: " : "time: ") + buf);
  }
  if (!in.git.empty()) {
    std::string branch = jsonutil::get<std::string>(in.git, "branch", "");
    if (!branch.empty()) {
      std::string line = branch;
      if (jsonutil::get<bool>(in.git, "dirty", false)) line += " (dirty)";
      int ahead = static_cast<int>(jsonutil::get_int(in.git, "ahead", 0));
      int behind = static_cast<int>(jsonutil::get_int(in.git, "behind", 0));
      if (ahead) line += " ahead " + std::to_string(ahead);
      if (behind) line += " behind " + std::to_string(behind);
      std::string op = jsonutil::get<std::string>(in.git, "operation", "");
      if (!op.empty()) line += " [" + op + " in progress]";
      lines.push_back("git: " + line);
    }
  }

  // 会话级配置：权限 / 模式 / 标题 / 长期记忆 / 工作偏好。用户在会话中途就会改
  // 它们，放在前缀里等于每改一次就丢一次 provider 的 prompt 缓存。st 里的空值
  // 退回 ContextInput（子代理的 loop 没有 runtime_state，走的就是这条）。
  // 权限 / 模式：现在的三档是 MANUAL / SEMI / AUTO，而文件权限只是它的一个
  // 结果——不是三个独立的权限档。
  //
  // 这里以前写的是 "permissive = 项目内直接改、项目外和系统操作要批准"，那套
  // 逐路径提问已经不存在了：UI 的 apply_mode 只发 approve(手动) 或 full(半自动/
  // 自动)，逐路径确认只剩 deny-list。照旧文案讲给模型听，它会以为项目外写文件
  // 要征求同意，于是自己去想办法绕——多一轮废话，最后还是直接写。
  std::string perm = st.permission.empty() ? in.permission : st.permission;
  const bool auto_mode = st.auto_mode || in.auto_mode;
  {
    std::string mode_text;
    std::string perm_text;
    if (perm == "approve") {
      perm_text = zh(in) ? "写/删/联网/终端都先问用户（只有用户刚批准的那一次生效）"
                         : "write/delete/network/terminal ask first (the approval "
                           "covers that one call only)";
    } else {
      // full covers both 半自动 and 自动: the difference between them is whether
      // rounds continue, not what the tools may touch.
      perm_text = zh(in) ? "可读写整个文件系统，不再逐次询问（deny-list 仍然生效）"
                         : "full filesystem access, no per-call prompts (the deny "
                           "list still applies)";
    }
    if (perm == "approve" && auto_mode) {
      // Not reachable through the UI, but a stored session can hold both; the
      // tools follow `approve`, so say that instead of claiming 自动.
      mode_text = zh(in) ? "自动（但权限仍是逐次询问：工具会先问用户）"
                         : "auto, except tools still ask (permission is approve)";
    } else if (auto_mode) {
      mode_text = zh(in) ? "自动（一轮结束后若规划未闭合会继续）"
                         : "auto (continues while the plan is open)";
    } else {
      mode_text = zh(in) ? "半自动（放手执行，但每轮由用户触发）"
                         : "semi-auto (no prompts; each round is user-triggered)";
    }
    lines.push_back(kv(zh(in) ? "模式" : "mode", mode_text));
    lines.push_back(kv(zh(in) ? "文件权限" : "file permission", perm_text));
  }
  std::string title = st.session_title.empty() ? in.session_title : st.session_title;
  if (!title.empty()) lines.push_back(kv(zh(in) ? "会话" : "session", title));
  Json mem = (st.memory.is_object() && !st.memory.empty()) ? st.memory : in.memory;
  if (mem.is_object() && !mem.empty()) {
    lines.push_back(zh(in) ? "## 长期偏好（用户已确认）"
                           : "## Long-term preferences (confirmed by the user)");
    for (auto it = mem.begin(); it != mem.end(); ++it) {
      std::string v = it.value().is_string() ? it.value().get<std::string>()
                                             : it.value().dump();
      lines.push_back("- " + it.key() + ": " + v);
    }
  }
  // 工作偏好：用户的显式选择，优先级高于提示词里的默认建议。空值归一到默认，
  // 否则“从未设置过”和“选了默认项”在提示词里就区分不出来。
  // A FORK runs with allow_subagents=false: its rule set is "do the work
  // yourself", so telling it how to delegate (or how subagent permissions
  // work) directly contradicts the instructions it was given.
  if (in.allow_subagents) {
    // manual 模式会把 research_step 从工具里删掉（agent_host.cpp），提示词就不能
    // 再叫模型调它：调不到一次失败后，模型会把整段调度规则当成样板文字。
    const bool can_research = !tool_disabled(in, "research_step");
    std::string del = st.work_delegation.empty() ? in.work_delegation : st.work_delegation;
    if (del.empty()) del = "step";
    if (del == "none") {
      lines.push_back(zh(in)
          ? "- **用户选择了「不用子代理」**：不要调用 `complete_step`、`emit_steps`、"
            "`research_step` 或 `subagent_spawn`。所有工作都在主会话里做，"
            "工具过程就留在当前对话。这是用户的明确选择，不要自作主张派子代理。"
          : "- **The user chose \"no subagents\"**: do NOT call `complete_step`, "
            "`emit_steps`, `research_step` or `subagent_spawn`. Do all the work in "
            "the main conversation; the tool process stays in this transcript. "
            "This is an explicit choice - do not delegate anyway.");
    } else if (del == "parallel") {
      if (zh(in)) {
        lines.push_back(can_research
            ? "- **用户选择了「并行高效完成」**：清单里互不依赖的项用 `emit_steps` 并行完成；"
              "有依赖、或改同一个文件的项用 `complete_step` 逐项做（`emit_steps` 的依赖映射也能串行化它们）。"
              "你的责任是**调度**：先用 `research_step` 调研再建立 todo，然后用 `emit_steps` / "
              "`complete_step` 完成每一项，**不要自己完成**，尽量使用子代理做。"
              "todo 建好后的下一个动作默认就是 `emit_steps` / `complete_step`；"
              "在主会话里直接调 read_file / edit_file / terminal 是例外，不是默认。"
            : "- **用户选择了「并行高效完成」**：清单里互不依赖的项用 `emit_steps` 并行完成；"
              "有依赖、或改同一个文件的项用 `complete_step` 逐项做（`emit_steps` 的依赖映射也能串行化它们）。"
              "你的责任是**调度**：建立 todo，然后用 `emit_steps` / `complete_step` "
              "完成每一项，**不要自己完成**，尽量使用子代理做。"
              "todo 建好后的下一个动作默认就是 `emit_steps` / `complete_step`；"
              "在主会话里直接调 read_file / edit_file / terminal 是例外，不是默认。");
      } else {
        lines.push_back(can_research
            ? "- **The user chose \"parallel\"**: fire independent checklist items "
              "with `emit_steps` in one go; items that depend on each other or touch "
              "the same file go through `complete_step` (or the `emit_steps` "
              "dependency map). Your job is SCHEDULING: research with "
              "`research_step`, build the todo list, then complete every step with "
              "`emit_steps` / `complete_step`. **Do not do the work yourself** - "
              "delegate to subagents whenever you can."
            : "- **The user chose \"parallel\"**: fire independent checklist items "
              "with `emit_steps` in one go; items that depend on each other or touch "
              "the same file go through `complete_step` (or the `emit_steps` "
              "dependency map). Your job is SCHEDULING: build the todo list, then "
              "complete every step with `emit_steps` / `complete_step`. **Do not do "
              "the work yourself** - delegate to subagents whenever you can.");
      }
    } else {
      if (zh(in)) {
        lines.push_back(can_research
            ? "- **用户选择了「一步步做」**：先用 `research_step` 调研需求（只读，结论回给你），"
              "再逐项 `complete_step` 一步步完成，**不要自己完成**，尽量使用子代理做。"
              "todo 建好后的下一个动作默认就是 `complete_step`；"
              "在主会话里直接调 read_file / edit_file / terminal 是例外，不是默认。"
            : "- **用户选择了「一步步做」**：逐项 `complete_step` 一步步完成，"
              "**不要自己完成**，尽量使用子代理做。"
              "todo 建好后的下一个动作默认就是 `complete_step`；"
              "在主会话里直接调 read_file / edit_file / terminal 是例外，不是默认。");
      } else {
        lines.push_back(can_research
            ? "- **The user chose \"one step at a time\"**: research the request with "
              "`research_step` first, then one `complete_step` per item. **Do not do "
              "the work yourself** - delegate to subagents whenever you can."
            : "- **The user chose \"one step at a time\"**: one `complete_step` per item. "
              "**Do not do the work yourself** - delegate to subagents whenever you can.");
      }
    }
    // 派出去的子代理继承本会话的权限档；只有 research_step 被压成只读。
    //
    // 这条不写，模型会以为 "写文件要用户批准" 只约束它自己，于是把越界的写
    // 推给子代理去干——而 complete_step / emit_steps 派出的子代理拿的是同一个
    // 权限档，越界照样会被拒。写清楚，它就不会绕这一圈。
    lines.push_back(zh(in)
        ? "- **子代理的权限**：`complete_step` / `emit_steps` 派出的子代理继承本会话的"
          "文件权限，写操作受同一个 deny-list 约束"
        : "- **Subagent permissions**: agents spawned by `complete_step` / "
          "`emit_steps` INHERIT this session's file permission and are bound by the "
          "same deny list.");
  }
  std::string cad = st.work_cadence.empty() ? in.work_cadence : st.work_cadence;
  if (cad.empty()) cad = "report";
  if (cad == "long") {
    lines.push_back(zh(in)
        ? "- **用户选择了「长时间执行」**：把下一步写进 plan，plan 完成后如果目标还没达成，"
          "直接开一篇新 plan 继续，不要停下来等用户。只在确实需要用户决定时才停。"
        : "- **The user chose \"long run\"**: write the next step into the plan, "
          "and when the plan completes while the goal is unmet, start a NEW "
          "plan and keep going instead of stopping for the user. Stop only when "
          "a decision really is theirs.");
  } else {
    lines.push_back(zh(in)
        ? "- **用户选择了「及时汇报」**：每完成一轮就汇报，然后等用户决定下一步。"
        : "- **The user chose \"report promptly\"**: report at the end "
          "of each round, then wait for the user's decision.");
  }
  std::string des = st.work_design.empty() ? in.work_design : st.work_design;
  if (des.empty()) des = "model";
  if (des == "user") {
    lines.push_back(zh(in)
        ? "- **用户选择了「用户指定」**：涉及架构、接口、命名、目录结构、交互形态这类"
          "设计决定时，先问用户，不要自己定。实现细节（怎么循环、用什么容器）可以自己决定。"
        : "- **The user chose \"user decides\"**: when a decision is about architecture, "
          "interfaces, naming, directory layout or interaction shape, ASK the user "
          "instead of deciding. Implementation detail (loops, containers) is yours.");
  } else {
    lines.push_back(zh(in)
        ? "- **用户选择了「模型设计」**：设计细节由你自己决定并在汇报里说明理由，"
          "不要为了设计选择反复询问用户。只在目标本身不明确时才问。"
        : "- **The user chose \"model designs\"**: decide design details "
          "yourself and explain the reasoning in the report; do not interrupt for "
          "design choices. Ask only when the GOAL itself is unclear.");
  }

  // ONE compact status line above the details. The model repeatedly forgot
  // whether the checklist was finished and summarized while work remained
  // (auto mode kept going, the answer looked done). Make the completion state
  // an explicit, machine-like fact in the VOLATILE runtime block, not prose it
  // has to infer from a list.
  int todo_total = 0, todo_done = 0;
  if (st.todos.is_array()) {
    for (auto& t : st.todos) {
      if (!t.is_object()) continue;
      ++todo_total;
      if (jsonutil::get<bool>(t, "done", false)) ++todo_done;
    }
  }
  bool has_plan = st.plan.is_object() &&
                  jsonutil::get<bool>(st.plan, "exists", false);
  std::string plan_status =
      has_plan ? jsonutil::get<std::string>(st.plan, "status", "active")
               : std::string("none");
  if (todo_total > 0 || has_plan) {
    std::string line = zh(in) ? "状态: todo " : "status: todo ";
    line += std::to_string(todo_done) + "/" + std::to_string(todo_total);
    line += zh(in) ? "，plan: " : ", plan: ";
    line += plan_status;
    lines.push_back(line);
    if (todo_total > 0 && todo_done == todo_total) {
      lines.push_back(zh(in)
                          ? "清单已全部完成：todo_clear 清空已完成项；若 plan 仍为 active，继续按文档收尾。"
                          : "All checklist items are done: todo_clear them; if the "
                            "plan is still active, finish it before summarizing.");
    } else if (todo_total > todo_done) {
      // The contextual nudge: this line is in the VOLATILE block, so it is
      // re-sent on every model call and only appears while work is left. It
      // names the tool - "do the next item" alone was read as "do it yourself".
      if (in.allow_subagents) {
        lines.push_back(zh(in)
            ? "清单仍有未完成项：用 `complete_step`（逐项）或 `emit_steps`（并行）交给"
              "子代理做，**不要在主会话里自己 read_file / edit_file / terminal**；"
              "不要在本轮以总结收尾。"
            : "Checklist has open items: hand them to a subagent with "
              "`complete_step` (one at a time) or `emit_steps` (parallel) - do NOT "
              "run read_file / edit_file / terminal yourself in the main "
              "conversation; do not end this turn with a summary yet.");
      } else {
        lines.push_back(zh(in)
                            ? "清单仍有未完成项：先做下一项，不要在本轮以总结收尾。"
                            : "Checklist has open items: do the next one; do not end "
                              "this turn with a summary yet.");
      }
    }
  }

  // The plan is a DOCUMENT. The model does not need it re-printed every round
  // (it can be long) - what it needs is the fact that it exists, where it is,
  // and whether it is done, because that status is what auto mode follows.
  if (has_plan) {
    std::string status = jsonutil::get<std::string>(st.plan, "status", "active");
    std::string path = jsonutil::get<std::string>(st.plan, "path", "");
    std::string content = jsonutil::get<std::string>(st.plan, "content", "");
    std::string where = path.empty() ? std::string(".flashsight/sessions/<sid>/plans/")
                                     : path;
    if (zh(in)) {
      lines.push_back("规划文档: " + status + " (" + std::to_string(content.size()) +
                      " 字节) " + where);
      lines.push_back(status == "done"
                          ? "规划已标记完成，本轮可以收尾。"
                          : "规划未完成：用 plan_get 读全文，按文档拆出本轮 todo；"
                            "全部做完时 plan_update(status=\"done\")，"
                            "否则自动模式会继续。");
    } else {
      lines.push_back("plan document: " + status + " (" +
                      std::to_string(content.size()) + " bytes) " + where);
      lines.push_back(status == "done"
                          ? "The plan is marked done; wrap up this turn."
                          : "The plan is NOT done: read it (plan_get), derive this "
                            "round's todo list from it, and call "
                            "plan_update(status=\"done\") when everything is "
                            "complete - an active document keeps auto mode going.");
    }
  }

  if (st.todos.is_array() && !st.todos.empty()) {
    int pending = 0;
    std::vector<std::string> tl;
    for (auto& t : st.todos) {
      if (!t.is_object()) continue;
      bool done = jsonutil::get<bool>(t, "done", false);
      if (!done) ++pending;
      tl.push_back(std::string(done ? "[x] " : "[ ] ") +
                   jsonutil::get<std::string>(t, "task", ""));
    }
    lines.push_back((zh(in) ? "本轮清单（剩 " : "checklist (") + std::to_string(pending) +
                    (zh(in) ? " 项）:" : " open):"));
    for (auto& x : tl) lines.push_back(x);
  } else if (zh(in)) {
    // 一轮开头、还没有清单时，正是该调研的时候。这里只提 todo_add 会把模型
    // 直接推到写清单，跳过 research_step。
    if (in.allow_subagents && !tool_disabled(in, "research_step")) {
      lines.push_back("本轮还没有 todo：需求不明先用 `research_step` 调研，"
                      "再用 todo_add 建至少 1 项并保持到任务结束；纯问答可跳过。");
    } else {
      lines.push_back("本轮还没有 todo：动手前先用 todo_add 建至少 1 项，"
                      "并保持到任务结束；纯问答可跳过。");
    }
  } else {
    if (in.allow_subagents && !tool_disabled(in, "research_step")) {
      lines.push_back("No todo yet: if the request is not clear, research it with "
                      "`research_step` first, then add at least one todo_add item "
                      "and keep the list until the task is done (pure Q&A may skip).");
    } else {
      lines.push_back("No todo yet: add at least one todo_add item before working "
                      "and keep the list until the task is done (pure Q&A may skip).");
    }
  }

  if (st.subagents.is_array() && !st.subagents.empty()) {
    lines.push_back(zh(in) ? "子代理:" : "subagents:");
    for (auto& s : st.subagents) {
      if (!s.is_object()) continue;
      std::string id = jsonutil::get<std::string>(s, "id", "");
      std::string kind = jsonutil::get<std::string>(s, "kind", "");
      std::string status = jsonutil::get<std::string>(s, "status", "");
      std::string summary = jsonutil::get<std::string>(s, "summary", "");
      std::string line = "- " + id + " (" + kind + "): " + status;
      if (!summary.empty()) line += " - " + summary;
      lines.push_back(line);
    }
  }

  if (st.pending_wakes.is_array() && !st.pending_wakes.empty()) {
    lines.push_back(zh(in) ? "待唤醒事件:" : "pending wakes:");
    for (auto& w : st.pending_wakes) {
      if (!w.is_object()) continue;
      lines.push_back("- " + jsonutil::get<std::string>(w, "source", "") + " " +
                      jsonutil::get<std::string>(w, "ref", ""));
    }
  }

  // The model does not need the context percentage/tokens: it cannot act on
  // them (the host compacts automatically), and repeating them every round adds
  // noise to the prompt. The UI still shows the water level to the USER.

  if (!st.turn_note.empty()) lines.push_back(st.turn_note);
  // 工作偏好的变更：只追加，不重建提示词。
  if (!st.work_pref_note.empty()) lines.push_back(st.work_pref_note);

  // A VERY short nudge, every round. It REFERS to the rules section in the system
  // prompt instead of restating it (long contexts make the model forget; a
  // duplicated summary would drift from the real rules). The SYSTEM: prefix makes
  // it identifiable as a tool notice, not something the user typed.
  //
  // It MUST name the delegation tools for the main agent: this is the line the
  // model sees on EVERY call, so a summary that omits scheduling demotes
  // scheduling to a secondary rule. A fork gets the short form - its runtime
  // block must not mention tools it does not have.
  if (in.allow_subagents) {
    // manual 模式下 research_step 被删了：nudge 也不能点名它。
    const bool can_research = !tool_disabled(in, "research_step");
    if (zh(in)) {
      lines.push_back(can_research
          ? "SYSTEM: 记住【准则】：主会话第一选择是派活（research_step → todo → "
            "complete_step / emit_steps），不要自己动手；正确性优先，交付前检查；"
            "改文件只用 edit_file/write_file，terminal 只跑命令；"
            "一次精准的思考胜过十次无用尝试。"
          : "SYSTEM: 记住【准则】：主会话第一选择是派活（todo → "
            "complete_step / emit_steps），不要自己动手；正确性优先，交付前检查；"
            "改文件只用 edit_file/write_file，terminal 只跑命令；"
            "一次精准的思考胜过十次无用尝试。");
    } else {
      lines.push_back(can_research
          ? "SYSTEM: Remember [RULES]: in the main conversation the FIRST choice "
            "is delegation (research_step -> todo -> complete_step / emit_steps), "
            "not doing it yourself; correctness first, verify before delivery; "
            "edit files only with edit_file/write_file (terminal is for "
            "commands), and prefer one precise thought over ten blind tries."
          : "SYSTEM: Remember [RULES]: in the main conversation the FIRST choice "
            "is delegation (todo -> complete_step / emit_steps), not doing it "
            "yourself; correctness first, verify before delivery; edit files only "
            "with edit_file/write_file (terminal is for commands), and prefer one "
            "precise thought over ten blind tries.");
    }
  } else {
    lines.push_back(
        zh(in) ? "SYSTEM: 记住【准则】：正确性优先，交付前检查；改文件只用 "
                 "edit_file/write_file，terminal 只跑命令；一次精准的思考胜过十次无用尝试。"
               : "SYSTEM: Remember [RULES]: correctness first, verify before "
                 "delivery; edit files only with edit_file/write_file (terminal is "
                 "for commands), and prefer one precise thought over ten blind tries.");
  }

  if (lines.empty()) return std::string();
  return sanitize_utf8(join_lines(lines));
}

std::string AgentContext::wrap_user_turn(const std::string& runtime,
                                        const std::string& text) {
  if (runtime.empty()) return text;
  return "<runtime>\n" + runtime + "\n</runtime>\n\n<user>\n" + text + "\n</user>";
}

std::string AgentContext::unwrap_user_text(const std::string& content) {
  size_t open = content.find("<user>\n");
  if (open == std::string::npos) return content;
  size_t start = open + 7;
  size_t close = content.rfind("</user>");
  if (close == std::string::npos || close < start) return content;
  std::string out = content.substr(start, close - start);
  while (!out.empty() && out.back() == '\n') out.pop_back();
  return out;
}

}  // namespace fs
