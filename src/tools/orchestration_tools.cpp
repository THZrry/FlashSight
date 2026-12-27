// orchestration_tools.cpp - plan / subagent / workflow tools
#include "orchestration_tools.hpp"

namespace fs {

namespace {

FsResult need(const ToolContext& ctx,
              const std::function<FsResult(const Json&, Json*)>& fn,
              const Json& args) {
  if (!fn) return FsResult::error(ErrCode::kNotSupported, "host did not wire this tool");
  Json out = Json::object();
  FsResult r = fn(args, &out);
  if (!r.ok()) return r;
  return FsResult::success(out);
}

Json obj(std::initializer_list<std::pair<const char*, Json>> init) {
  Json j = Json::object();
  for (auto& kv : init) j[kv.first] = kv.second;
  return j;
}

}  // namespace

void register_orchestration_tools(ToolRegistry* registry) {
  // ----- plan --------------------------------------------------------------
  {
    ToolDef def;
    def.name = "plan_update";
    def.description =
        "写规划文档（会话目录 plans/ 下的编号 markdown）。The plan is a markdown "
        "document you own: write the whole task plan into it once (goal, approach, "
        "acceptance), then each round derive the next 任务列表 (todo_add) from it. "
        "Update the document when the approach changes. Start a NEW task plan with "
        "new=true (numbered, old plans stay). When EVERYTHING in it is "
        "done, call this with status=\"done\" - an active document is what keeps "
        "auto mode going. content replaces the document; omit it to only change "
        "the status.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"content", obj({{"type", "string"},
                         {"description",
                          "整篇规划文档（markdown，全量替换）. The full document; "
                          "omit to keep the current body."}})},
        {"status", obj({{"type", "string"},
                        {"enum", Json::array({"active", "done"})},
                        {"description",
                         "active=还在做（默认，会让自动模式继续）；"
                         "done=规划完成（自动模式停止）. active is the default."}})},
        {"new", obj({{"type", "boolean"},
                     {"description",
                      "true=开始下一篇规划（旧文档保留，编号+1）；默认 false. "
                      "Use true when starting a NEW task plan instead of rewriting "
                      "the current one."}})},
    });
    def.parameters = params;
    registry->register_tool("plan_update", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        req["op"] = "update";
        return need(ctx, ctx.plan_op, req);
      });
  }
  {
    ToolDef def;
    def.name = "plan_get";
    def.description =
        "读取当前规划文档（会话目录 plans/ 下编号最大的一篇）. Read the current plan "
        "document: "
        "{exists, status, content, path}. Re-read it before deciding the next "
        "task list.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = Json::object();
    def.parameters = params;
    registry->register_tool("plan_get", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = Json::object();
        req["op"] = "get";
        return need(ctx, ctx.plan_op, req);
      });
  }

  // ----- scheduled wake ----------------------------------------------------
  {
    ToolDef def;
    def.name = "wake_schedule";
    def.description =
        "安排一次定时唤醒：delayMs 之后自动重新开始本会话的一轮。Schedule ONE "
        "future turn. Do NOT sleep inside terminal_exec for a delay: that pins a "
        "turn and a text-only wait produces nothing. Call this, end the current "
        "turn, and the scheduler will resume you with a SYSTEM note at the due "
        "time; put what should happen then in `note` (it is shown back to you). "
        "Only one pending wake per session; scheduling again replaces it.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"delayMs", obj({{"type", "integer"},
                         {"description", "从现在起多少毫秒后唤醒 (>=1)"}})},
        {"note", obj({{"type", "string"},
                      {"description", "到点后要做什么（自包含，会作为唤醒提示回传）"}})},
    });
    params["required"] = Json::array({"delayMs"});
    def.parameters = params;
    registry->register_tool("wake_schedule", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        req["op"] = "schedule";
        return need(ctx, ctx.wake_op, req);
      });
  }
  {
    ToolDef def;
    def.name = "wake_cancel";
    def.description = "取消本会话尚未到点的唤醒. Cancel the pending scheduled wake.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = Json::object();
    def.parameters = params;
    registry->register_tool("wake_cancel", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        (void)args;
        return need(ctx, ctx.wake_op, Json{{"op", "cancel"}});
      });
  }
  {
    ToolDef def;
    def.name = "wake_list";
    def.description = "查看本会话的待唤醒事件. List pending wakes for this session.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = Json::object();
    def.parameters = params;
    registry->register_tool("wake_list", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        (void)args;
        return need(ctx, ctx.wake_op, Json{{"op", "list"}});
      });
  }

  // ----- subagents ---------------------------------------------------------
  // ----- subagents ---------------------------------------------------------
  {
    // THE GENERIC ESCAPE HATCH, not the recommended path.
    //
    // This used to advertise `kind: local-research|complete-step|...` and tell
    // the model to "use one complete-step per checklist item" - while separate
    // `research_step` / `complete_step` tools offered exactly that. Two ways to
    // say the same thing, one of which required the model to know an internal
    // preset name, so it picked whichever it happened to read first.
    //
    // `research_step` / `complete_step` / `emit_steps` ARE the agents now; this
    // one only spawns a raw preset for a job none of them describes.
    ToolDef def;
    def.name = "subagent_spawn";
    def.description =
        "\u6d3e\u4e00\u4e2a\u539f\u59cb\u9884\u7f6e\u5b50\u4ee3\u7406\uff08\u4e0a\u4e0b\u6587\u9694\u79bb\uff09. Raw preset spawn: most work should use "
        "`research_step` (investigate) or `complete_step` (implement one item) "
        "instead - those tools ARE their agent, so no preset name is involved. "
        "Use this one only when you need a preset neither of them is: "
        "local-research (writable research), readonly-research (cannot write), "
        "research (read-only, the agent behind research_step), explore. "
        "complete-step and step are INTERNAL to complete_step / emit_steps and "
        "are rejected here. "
        "The transcript stays out of this conversation; you get a summary back. "
        "task \u5fc5\u987b\u81ea\u5305\u542b\uff08\u5b50\u4ee3\u7406\u770b\u4e0d\u5230\u672c\u4f1a\u8bdd\uff09. The task must be self-contained.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"kind", obj({{"type", "string"},
                      {"description",
                       "\u9884\u7f6e\u4ee3\u7406\u540d\uff1alocal-research|readonly-research|research|explore\uff08\u7f3a\u7701 research\uff09"}})},
        {"task", obj({{"type", "string"},
                      {"description", "\u76ee\u6807 + \u5df2\u77e5\u4fe1\u606f + \u9a8c\u6536\u6807\u51c6 goal + facts + acceptance"}})},
        {"step", obj({{"type", "string"},
                      {"description", "\u6e05\u5355\u9879\u6807\u9898\uff08\u7528\u4e8e\u8fdb\u5ea6\u663e\u793a\u4e0e\u7ed3\u679c\u5f52\u6863\uff09checklist item"}})},
        {"todoId", obj({{"type", "integer"},
                        {"description", "\u5bf9\u5e94 todo \u9879 id\uff1b\u5b8c\u6210\u540e\u81ea\u52a8\u52fe\u9009"}})},
        {"timeoutMs", obj({{"type", "integer"}, {"description", "0=\u4e0d\u9650"}})},
        {"wait", obj({{"type", "boolean"},
                      {"description", "true=\u963b\u585e\u7b49\u7ed3\u679c blocking (default false)"}})},
    });
    params["required"] = Json::array({"task"});
    def.parameters = params;
    registry->register_tool("subagent_spawn", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        req["op"] = "spawn";
        // The model is a SETTING (model.role.main), never a tool argument.
        req.erase("model");
        return need(ctx, ctx.subagent_op, req);
      });
  }
  {
    // A first-class name for the most important delegation. The model had to
    // spell `subagent_spawn(kind:"complete-step", wait:true)` and mostly did not
    // use it, doing the steps inline; a dedicated tool with a short description
    // is what makes it the default for implementation work.
    ToolDef def;
    def.name = "complete_step";
    def.description =
        "\u6267\u884c\u4e00\u4e2a\u72ec\u7acb\u5b9e\u73b0\u6b65\u9aa4\uff08\u4e0a\u4e0b\u6587\u9694\u79bb\uff0c\u963b\u585e\u8fd4\u56de\u6458\u8981\uff09. Run ONE self-contained "
        "implementation step in an isolated subagent, blocking until it reports, "
        "and get only its summary back into this conversation. The real tool "
        "calls are shown inline while it works and then archived in the subagent "
        "panel. THE FIRST CHOICE for every implementation step: any work that reads or "
        "changes multiple files or runs several commands is one step, and doing "
        "it inline is what makes the main context explode. Do not wait for the "
        "user to ask; after planning, delegate step by step. `task` must be "
        "self-contained (the subagent cannot see this conversation).\n\n"
        "This tool IS the subagent - there is no preset or kind to choose. "
        "For several INDEPENDENT items use `emit_steps` instead of calling this "
        "one repeatedly: they run in parallel there.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"task", obj({{"type", "string"},
                      {"description", "目标 + 已知信息 + 验收标准（自包含）"}})},
        {"step", obj({{"type", "string"},
                      {"description", "清单项标题（用于进度显示与结果归档）"}})},
        {"todoId", obj({{"type", "integer"},
                        {"description", "对应 todo 项 id；完成后自动勾选"}})},
        {"timeoutMs", obj({{"type", "integer"}, {"description", "0=不限"}})},
    });
    params["required"] = Json::array({"task"});
    def.parameters = params;
    registry->register_tool("complete_step", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        // Its OWN op, not spawn+kind: the host resolves "complete" to a writable
        // agent that owns one checklist item. Leaving that as a `kind` string
        // let a call shaped like complete_step run a read-only agent for work
        // that had to compile.
        req["op"] = "complete";
        // kind is an internal preset name (it decides read-only vs writable) and
        // the host derives it from `op`; leaving a model-supplied one here would
        // make the request describe a preset this call does not run.
        req.erase("kind");
        // The model is a SETTING (model.role.completeStep), not a tool argument.
        req.erase("model");
        return need(ctx, ctx.subagent_op, req);
      });
  }
  {
    // RESEARCH before planning: a research-only delegation that is never a
    // checklist item.
    //
    // `complete_step` IMPLEMENTS one todo; a requirement has to be understood
    // before a todo list can be written, and doing that inline with
    // read_file/find_files burns the main context on material the model only
    // needs ONCE (the answer, not the files).
    //
    // Its result is a normal tool result, so the plan and the checklist are
    // still written by the MAIN agent - research_step never touches todos.
    // Unrelated to emit_steps: usable whether or not the round delegates in
    // parallel. Not available in manual mode (see build_context): a manual round
    // is one exchange the user drives and is watching.
    ToolDef def;
    def.name = "research_step";
    def.description =
        "\u8c03\u7814\u7528\u6237\u9700\u6c42\uff08\u53ea\u8bfb\u5b50\u4ee3\u7406\uff0c\u7ed3\u679c\u56de\u4e3b\u4ee3\u7406\uff09. THIS IS THE FIRST CALL OF A ROUND "
        "when the request is not fully understood: research what the user is "
        "asking for in a READ-ONLY subagent and get back a summary only. Call it "
        "BEFORE writing the todo list - read the relevant files, find how "
        "something works, or look up an API, then plan from the answer. Doing "
        "that inline with read_file/find_files spends the main context on "
        "material used once. It never writes todos or code: after reading its "
        "answer YOU write the plan and the todo list. `task` must be "
        "self-contained.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"task", obj({{"type", "string"},
                      {"description",
                       "\u8981\u8c03\u7814\u7684\u95ee\u9898 + \u5df2\u77e5\u4fe1\u606f + \u4ea4\u4ed8\u6807\u51c6\uff08\u81ea\u5305\u542b\uff09"}})},
        {"timeoutMs", obj({{"type", "integer"}, {"description", "0=\u4e0d\u9650"}})},
    });
    params["required"] = Json::array({"task"});
    def.parameters = params;
    registry->register_tool("research_step", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        // Its OWN op: the host fixes the preset (read-only) and never lets this
        // touch the checklist, regardless of what the model put in the arguments.
        req["op"] = "research";
        // Not a checklist item - stripped by the host too, but leaving it here
        // would make the request describe something the call cannot do.
        req.erase("step");
        req.erase("todoId");
        // Same for kind: the host derives the (read-only) preset from `op`.
        req.erase("kind");
        // Same for model: research_step follows model.role.completeStep.
        req.erase("model");
        return need(ctx, ctx.subagent_op, req);
      });
  }
  {
    // PARALLEL delegation: hand over the whole checklist as a dependency graph
    // and let the host fan it out.
    //
    // `deps` uses the SAME shape as the todo `deps` field ({todoId: [depId...]})
    // so the model does not have to learn a second notation. Only the ids
    // PRESENT in the map are emitted: a todo added while the graph runs is not a
    // key, so it stays out - which is what keeps a running graph stable.
    //
    // This is a NORMAL subagent call (subagent_spawn semantics): only
    // `complete_step` is the special one that behaves like the main agent.
    ToolDef def;
    def.name = "emit_steps";
    def.description =
        "并行发射本轮 todo 的子代理（有向图求解后按依赖分批并行）. THE FIRST CHOICE when the "
        "checklist has independent items: hand the whole checklist to the host "
        "as a dependency graph and it launches every step in a normal subagent, "
        "in PARALLEL where the graph allows it. Use `complete_step` instead for a "
        "single item, or when items must run one at a time. `deps` maps a todo id to the ids "
        "it waits for: {\"3\":[1,2]} means 3 starts only after 1 and 2 finish; an "
        "empty list means it can start immediately. Only the ids listed here are "
        "emitted - do not edit the todo list while it runs.\n\n"
        "发射后立即返回，只报告启动了哪些 id，**不等待**子代理结束：其余波次在后台"
        "按依赖陆续启动。需要摘要时稍后自行调 `subagent_waitall` 收集。用户的引导"
        "不打断这个过程，引导随下一次模型调用送达。\n\n"
        "RETURNS IMMEDIATELY with the ids it started: the steps keep running in "
        "the background (they appear nested in the subagent panel), and the "
        "remaining waves are launched as their dependencies finish. Call "
        "`subagent_waitall` yourself later to collect the summaries; a steer does "
        "not interrupt anything, it arrives with the next model call.";
    Json params = Json::object();
    params["type"] = "object";
    Json props = Json::object();
    props["deps"] = obj({
        {"type", "object"},
        {"description",
         "{\"todoId\": [\u4f9d\u8d56\u7684 todo id...]}\uff1b\u7a7a\u6570\u7ec4=\u53ef\u7acb\u5373\u5f00\u59cb"},
        {"additionalProperties",
         obj({{"type", "array"}, {"items", obj({{"type", "integer"}})}})}});
    props["timeoutMs"] = obj({{"type", "integer"}, {"description", "0=\u4e0d\u9650"}});
    params["properties"] = props;
    params["required"] = Json::array({"deps"});
    def.parameters = params;
    registry->register_tool("emit_steps", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        req["op"] = "emitSteps";
        // The model is a SETTING (model.role.emitSteps), not a tool argument.
        req.erase("model");
        return need(ctx, ctx.subagent_op, req);
      });
  }
  {
    ToolDef def;
    def.name = "subagent_waitall";
    def.description =
        "等待所有已发射的子代理结束并返回摘要. Wait for every subagent still "
        "running for this session and return their summaries. Call it yourself "
        "when steps are still running (a previous wait hit `timedOut`, or the turn "
        "stopped). The wait ends only on completion, cancellation or `timeoutMs` - "
        "a steer does not interrupt it; the guidance is delivered with the next "
        "model call.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"timeoutMs", obj({{"type", "integer"}, {"description", "0=\u4e0d\u9650"}})}});
    def.parameters = params;
    registry->register_tool("subagent_waitall", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        req["op"] = "waitAll";
        return need(ctx, ctx.subagent_op, req);
      });
  }
  {
    ToolDef def;
    def.name = "subagent_list";
    def.description = "列出本会话的子代理及状态. List this session's subagents.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = Json::object();
    def.parameters = params;
    registry->register_tool("subagent_list", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = Json::object();
        req["op"] = "list";
        return need(ctx, ctx.subagent_op, req);
      });
  }
  {
    ToolDef def;
    def.name = "subagent_follow_up";
    def.description =
        "给已结束的子代理追加任务，让它在原有上下文里继续干（同步返回新的摘要）. "
        "Continue a FINISHED subagent with more work in the same context, "
        "returning the new summary. Use this instead of spawning a second agent "
        "for the same area: the run keeps the earlier transcript, so the subagent "
        "still knows what it already read and changed.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"id", obj({{"type", "string"}, {"description", "子代理 id（subagent_spawn 返回的）"}})},
        {"text", obj({{"type", "string"},
                      {"description", "追加的任务/引导（自包含：要做什么、验收标准）"}})}});
    params["required"] = Json::array({"id", "text"});
    def.parameters = params;
    registry->register_tool("subagent_follow_up", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        req["op"] = "followUp";
        return need(ctx, ctx.subagent_op, req);
      });
  }
  {
    ToolDef def;
    def.name = "subagent_cancel";
    def.description = "取消子代理. Cancel a running subagent.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"id", obj({{"type", "string"}, {"description", "子代理 id"}})} });
    params["required"] = Json::array({"id"});
    def.parameters = params;
    registry->register_tool("subagent_cancel", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        req["op"] = "cancel";
        return need(ctx, ctx.subagent_op, req);
      });
  }
  {
    ToolDef def;
    def.name = "subagent_steer";
    def.description =
        "给运行中的子代理追加引导. Send additional guidance to a running subagent.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"id", obj({{"type", "string"}, {"description", "子代理 id"}})},
        {"text", obj({{"type", "string"}, {"description", "引导内容 guidance"}})}});
    params["required"] = Json::array({"id", "text"});
    def.parameters = params;
    registry->register_tool("subagent_steer", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        req["op"] = "steer";
        return need(ctx, ctx.subagent_op, req);
      });
  }

  // ----- workflow ----------------------------------------------------------
  {
    ToolDef def;
    def.name = "workflow_list";
    def.description =
        "列出可用工作流定义与运行实例. List workflow definitions and runs. "
        "只有需要反复执行/逐步重试的流水线才用工作流，一次性任务用 todo。";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = Json::object();
    def.parameters = params;
    registry->register_tool("workflow_list", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = Json::object();
        req["op"] = "list";
        return need(ctx, ctx.workflow_op, req);
      });
  }
  {
    // 规划工作流：模型提出步骤，用户允许后才执行。
    //
    // This replaced `workflow_start`, which let the MODEL start a pipeline on its
    // own. That is not what a workflow is here: the user approves the plan first
    // (the sidebar shows it with 允许 / 拒绝), because a pipeline spends real time
    // and tokens across several subagents.
    ToolDef def;
    def.name = "workflow_plan";
    def.description =
        "规划一个工作流并提交给用户批准. Propose a multi-step workflow for the "
        "USER TO APPROVE; nothing runs until they allow it. 每步由子代理执行，"
        "失败只影响该步（可重试/跳过）。一次性任务用 todo，不要用这个。";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"goal", obj({{"type", "string"},
                      {"description", "总体目标（工作流名）goal / workflow name"}})},
        {"steps", obj({{"type", "array"},
                       {"description",
                        "[{title, task?, kind?}]：title 是一步的名字，task 给子代理的"
                        "具体任务（默认等于 title），kind 默认 complete-step"}})} });
    params["required"] = Json::array({"goal", "steps"});
    def.parameters = params;
    registry->register_tool("workflow_plan", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        Json req = args;
        req["op"] = "propose";
        return need(ctx, ctx.workflow_op, req);
      });
  }
  {
    // Emergency brake for an automatic run. This is deliberately a TOOL the
    // model must call explicitly, not a normal control: it exists for the case
    // where continuing would be wrong or impossible (the task cannot proceed,
    // the plan is contradictory, the user must decide something). Ordinary
    // uncertainty should be parked in the plan/todo and other work continued.
    ToolDef def;
    def.name = "auto_stop";
    def.description =
        "强制结束自动续跑（仅当确实无法继续或必须由用户决定时使用，平常不要用）。"
        "Emergency stop for AUTO mode. Do NOT use it for ordinary uncertainty: put "
        "the blocked item in the plan/todo and continue other work. Use it only "
        "when no safe next step exists; the current turn finishes and no further "
        "auto round starts.";
    Json params = Json::object();
    params["type"] = "object";
    params["properties"] = obj({
        {"reason", obj({{"type", "string"},
                        {"description", "为什么必须停止 / why no safe step remains"}})},
    });
    params["required"] = Json::array({"reason"});
    def.parameters = params;
    registry->register_tool("auto_stop", def,
      [](const ToolContext& ctx, const Json& args) -> FsResult {
        if (!ctx.stop_auto) {
          return FsResult::error(ErrCode::kNotSupported, "auto mode not wired");
        }
        FsResult r = ctx.stop_auto();
        if (!r.ok()) return r;
        return FsResult::success(
            Json{{"stopped", true},
                 {"reason", jsonutil::get<std::string>(args, "reason", "")}});
      });
  }
}

}  // namespace fs
