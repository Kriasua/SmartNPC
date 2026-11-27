# 事件驱动 agent：世界总线 + 每 NPC 队列 + 五档投递

**Status**: accepted (2026-11-19)

NPC 的大脑目前是命令驱动的：玩家输入一句话，`SendRequestToLLM()` 开一轮 ReAct 循环，除此之外它什么都不做。
我们把它改成事件驱动：世界级事件总线发布类型化事件，每只 NPC 有自己的队列与 2 秒的 Persona 节拍；
事件按五档投递（搭车 / 分批 / 清出 / 抢占 / 打断），一次触发把一批事件交给模型，模型在一条有界的
「决策链」里调用即时工具直到 `final_answer`（或 `noop`）。`move_to` 改为非阻塞，完成或失败作为 `ActionCompleted`
事件回来（原草案称 `MoveFinished`，实现统一为 `ActionCompleted`）；打断会清空队列、终止在飞推理并强制 `idle`。自身属性变化（首批接「进出带 `Region` 标签的
区域 Actor，带离开滞回」）是唯一的事件自触发源：没有自信号，空闲时零模型调用。

## Considered Options

- **纯 EDF（最早截止优先）**：能表达「何时处理」，表达不了「杀不杀、丢不丢」，被五档取代。
- **紧急度 = 引擎反射**（被打就直接切 Combat）：会让引擎成为第二个行为写入者；只保留「停」。
- **所有工具结果都事件化**：拆散决策链的因果、调用数上升；工具结果留在链内。
- **`move_to` 继续阻塞**：30 秒盲窗与「持续接收信息流」直接冲突。
- **周期性自信号（SelfTick）**：轮询成本与噪声；改成属性变化驱动，空闲零调用。
- **流式输出**：只会让抢占更保守，还要写 SSE 解析；`stream=false` 保留。

## Consequences

- `AIBench` 删除（固定题库只在有轮次的模型下才有意义）；计费与 token 统计保留，改为按决策与事件埋点。
- 历史模型改为「一批事件 digest + 原始 JSON 决策」；`noop`、失败、被取消的推理不进转录（例外：含玩家说话或被打断的批次即使 `noop` 也进转录，见 ADR-0002）。
- 到达由行为树自己回 `idle`；控制器只清 pending move 并发 `ActionCompleted`。
  打断与失败路径的强制 `idle` 是引擎唯一的写行为权限——红线改写为「引擎可以停，只有模型能启动新的行为」（详见 [ADR-0002](0002-engine-may-stop-only-model-may-start.md)）。
- 仓库里的 Spec Kit 宪法（`.specify/memory/constitution.md`）写着「LLM 只切换枚举」「历史裁到
  `MaxTurns*2`」「协议只有 final_answer / tool_call」，与本文冲突。本仓库的实际流程是 `to-spec`，
  不读它；若将来启用 Spec Kit，先改宪法。
- 关联文档（已于 2026-11-27 同步）：`README.md`、`Docs/项目现状与路线图.md`、`CLAUDE.md`、`Docs/AIBrainComponent详解.md`、`Docs/演示脚本.md`。
