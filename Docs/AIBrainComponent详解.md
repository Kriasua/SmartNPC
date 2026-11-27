# `UAIBrainComponent` 详解（事件驱动 Agent 版）

> **更新日期：2026-11-27**（已与事件驱动 Agent 票 01–08 源码同步；若后续代码继续演进，始终以源码为准）。
>
> 对应源码：
> - [Source/SmartNPC/Public/AIBrainComponent.h](../Source/SmartNPC/Public/AIBrainComponent.h)
> - [Source/SmartNPC/Private/AIBrainComponent.cpp](../Source/SmartNPC/Private/AIBrainComponent.cpp)
>
> 关联阅读：[`GLOSSARY.md`](../GLOSSARY.md)（领域词汇）、[`Docs/adr/0001-event-driven-agent.md`](adr/0001-event-driven-agent.md)（事件驱动架构）、[`Docs/adr/0002-engine-may-stop-only-model-may-start.md`](adr/0002-engine-may-stop-only-model-may-start.md)（引擎写行为红线）、[`Docs/项目现状与路线图.md`](项目现状与路线图.md)。

---

## 一、先搞懂的 UE C++ 常见概念

| 概念 | 含义 |
|------|------|
| **UObject** | 受 UE 反射与 GC（垃圾回收）管理的对象基类。 |
| **Actor / Component** | Actor 是世界里的实体；`UActorComponent` 挂在 Actor 上提供能力（`UAIBrainComponent` 挂在猫的 Pawn 上）。 |
| **`UWorldSubsystem`** | 生命周期与 `UWorld` 绑定的世界级单例（本项目的 `USmartNPCEventBus` 与 `USmartNPCTelemetrySubsystem` 都是它，且只在 Game / PIE 世界创建）。 |
| **`UDeveloperSettings`** | 自动出现在「Project Settings」里的集中配置类（本项目的 `USmartNPCAgentSettings`）。 |
| **`UCLASS` / `USTRUCT` / `UENUM`** | UHT（Unreal Header Tool）反射宏；头文件中 `*.generated.h` **必须是最后一个 `#include`**，且不能手写。 |
| **`UPROPERTY` / `UFUNCTION`** | 向编辑器 Details 面板、序列化或蓝图暴露成员与方法；**`Transient`** 表示永不序列化进资产。 |
| **`TWeakObjectPtr<T>`** | 弱引用指针：不阻止 GC，异步回调（HTTP / `AsyncTask`）里必须通过它检查对象是否仍存活，绝不裸捕获 `this`。 |
| **`TSharedPtr` / `TSharedRef`** | 非 UObject 的引用计数智能指针（UE 的 `IHttpRequest`、`FJsonObject` 都用它）。 |
| **`SMARTNPC_API`** | 当前运行时模块 `SmartNPC` 的导出宏。 |

---

## 二、总体定位：从「一问一答」到「事件驱动大脑」

`UAIBrainComponent` 不再直接暴露"发一条消息立刻调模型"的同步通道，而是作为每只 NPC 私有的**事件接收器、调度器与有界决策链执行器**：

```
外部事件源（AIChat / AIStop / 感知变化 / 动作完成 / 区域变化）
    │
    ▼  定向发布（Publish*）
USmartNPCEventBus（世界级 UWorldSubsystem，只做发布与分发）
    │
    ▼  friend 唯一入口：HandleWorldEvent(Event)
UAIBrainComponent（每只 NPC 私有）
    ├─ 打断（Interrupted）──► HandleInterrupt()：清队列 → 丢弃在飞批次 → 取消调用 → OnNPCInterrupted(ForceIdle) → 单事件开批
    └─ 普通事件 ──► EnqueueEvent()（按 MergeKey 合并 + 上限裁剪）
                      ├─ 抢占（Preempt）：若链在飞且 ToolStepCount==0，杀调用并整批回队重开；否则退化为清出
                      ├─ 清出（Flush）：空闲立即成批；在飞等链结束（ScheduleNextBatch）
                      └─ 分批（Debounce）/ 搭车（Piggyback）：等 TickComponent 驱动的 Persona 节拍（默认 2s）
    │
    ▼  TryStartNextBatch() → StartDecisionChain()
构造批次 digest（[事件] {...}）→ 裁剪转录（K + token 预算）→ IssueRequest()（stream=false，分配 CallSerial）
    │
    ▼  OnLLMHttpComplete(CallSerial, ...)
校验 CallSerial（丢弃迟到回调）→ RecordUsage() → ParseDecision()
    ├─ tool_call ──► OnNPCDecision（带 DecisionSerial + Step）──► 控制器执行工具 ──► ReportToolResult() ──► [观察] 续链（最多 MaxToolSteps=3）
    ├─ final_answer ──► 写转录 + 消费批次 + BroadcastOnGameThread(OnLLMChatFinished) + ScheduleNextBatch()
    └─ noop ──► 消费批次（仅含玩家说话或打断时写转录，否则弹回 digest）+ ScheduleNextBatch()
```

### 核心边界（不可违背的契约）

1. **事件是唯一入口**：`HandleWorldEvent()` 是 `private`，只有 `friend class USmartNPCEventBus` 能调用。即使是蓝图或旧接口 `SendRequestToLLM(UserMessage)`，内部也只做一件事——通过 `USmartNPCEventBus::PublishPlayerSpeech()` 发布一条 `PlayerSpeech` 事件。
2. **工具结果不是事件**：`ReportToolResult()` 只在当前决策链内部把 `FToolResult` 包装成 `[观察] {...}` 放进 `LoopObservations`，不进事件总线、不进事件队列、也不写入长期转录 `ConversationMessages`。
3. **大脑碰不到黑板**：决策输出通过 `OnNPCDecision`（工具调用）和 `OnNPCInterrupted`（硬打断）广播给 `ASteampuckCatAIController`；红线是「引擎可以停，只有模型能启动新的行为」（[ADR-0002](adr/0002-engine-may-stop-only-model-may-start.md)）。
4. **空闲零调用**：没有自信号（SelfTick）；`TickComponent` 只按 `PersonaTickSeconds` 检查队列，没有到期事件时零模型调用。

---

## 三、`AIBrainComponent.h` 核心类型与配置

### 1. 委托（对外输出通道）

- **`FOnLLMChatFinished(bool bSuccess, FString Message)`**：台词与错误提示出口，始终通过 `BroadcastOnGameThread()` 切回游戏线程广播（驱动猫头顶气泡 `WBP_BubbleSpeech` 与蓝图打印）。
- **`FOnNPCDecision(FNPCDecision Decision)`**：结构化工具调用出口，由 `ASteampuckCatAIController::HandleLLMDecision()` 订阅并查表执行。
- **`FOnNPCInterrupted(FString Reason)`**：硬打断出口，由控制器订阅并调用 `ForceIdle("interrupt")`。标记为 `BlueprintAssignable`，未来接入 UI 按钮无需改大脑。

### 2. 协议与工具结构体

- **`FNPCDecision`**：单次模型输出解析后的结构，对应三选一 JSON 协议：
  - `{"type":"final_answer","text":"..."}` → `bFinalAnswer = true`、`Speech`
  - `{"type":"tool_call","tool":"<id>","args":{...}}` → `ToolId`、`Target`
  - `{"type":"noop"}` → `bNoop = true`
  - 同时携带 **`DecisionSerial`**（等于当前批次编号 `ActiveBatchId`）与 **`Step`**（当前步数），供行为层回填工具结果时原样带回，防止迟到的工具结果污染新链。
- **`FToolResult`**：行为层通过 `ReportToolResult()` 回填的结构化工具结果，含 `ToolId`、`bOk`、`Status`（`Succeeded` / `Started` / `Failed` / `Rejected` / `TimedOut`）、`ResultJson`、`ErrorCode`、`ErrorHint`，以及原样带回的 `DecisionSerial` / `Step`。
  - 注意：`move_to` 为非阻塞工具（`EToolKind::AsyncBT`），启动成功即回填 `Status = "Started"`，决策链即可收尾；到达或失败由行为树上报控制器后另发 `ActionCompleted` 事件。

### 3. 面板快照结构体（只读数据面）

- **`FSmartNPCEventDebugLine`** 与 **`FSmartNPCAgentDebugSnapshot`**：由 `GetDebugSnapshot(Out)` 一次性填充，供 `USmartNPCAgentDebugWidget` 定时刷新（默认 `0.25 s`），避免 UI 反射组件私有队列或产生任何模型调用。

### 4. 模型、转录与计费配置

| 成员 | 默认值 | 说明 |
|------|--------|------|
| `Provider` | `DeepSeek` | `ELLMProvider::DeepSeek` / `LocalQwen`；编辑器改选后 `PostEditChangeProperty` 自动调用 `ApplyProviderDefaults()`，运行时以 `Provider` 为唯一权威 |
| `LLM_BaseUrl` / `LLM_Model` | `https://api.deepseek.com` / `deepseek-flash` | 云端连接参数（`deepseek-chat` / `deepseek-reasoner` 已停用） |
| `LocalBaseUrl` / `LocalModel` | `http://localhost:11434/v1` / `qwen3:8b` | 本地 Ollama 连接参数；本地模式下自动不发送 `response_format` 与 `thinking` |
| `LLM_API_Key` | 空（`Transient` + `DeprecatedProperty`） | 历史遗留字段，物理上禁止序列化进关卡/蓝图；真实密钥由 `GetLLMAPIKey()` 每次调用现取 |
| `MaxDecisionHistory` | `10` | 转录最多保留最近 K 对成功决策（`digest` + 原始 JSON） |
| `PromptTokenBudget` | `4000` | 开链前粗估 `system + history + digest` token 上限，超预算从最旧整对裁起（至少保留最新一对） |
| `MaxToolSteps` | `3` | 单条决策链最多允许执行的工具步数 |
| `MaxOutputTokens` / `Temperature` / `MaxRetries` | `512` / `0.0` / `1` | 输出上限、采样温度、空内容/解析失败重试上限（HTTP 错误不重试） |
| `PriceInputHitPerM` / `PriceInputMissPerM` / `PriceOutputPerM` | `0.04` / `2.0` / `8.0` | `deepseek-flash` 高峰单价（元 / 百万 tokens） |

> 队列上限（32）、每批上限（8）、事件 TTL（30 s）、重投上限（2）与 Persona 节拍（2.0 s）**不在组件上**，而是集中存放在 `USmartNPCAgentSettings`（Project Settings → Game → SmartNPC Agent）。

---

## 四、`AIBrainComponent.cpp` 核心流程走读

### 1. 生命周期与 Persona 节拍

- **`BeginPlay()`**：向 `USmartNPCEventBus::Get(GetWorld())` 注册自己（`RegisterReceiver(this)`），并打印当前 `PersonaTickSeconds`。
- **`EndPlay()`**：调用 `CancelInFlightCall()`（把 `ActiveCallSerial` 归零并取消 HTTP 请求），再向事件总线退订。注意 `EndPlay` 故意**不写埋点**，避免在世界拆除时新建半截 CSV。
- **`TickComponent()` → `RunPersonaTick()`**：累加 `DeltaTime`，达到 `PersonaTickSeconds` 后用 `FMath::Fmod` 保持相位（避免卡顿补发多拍）；若当前没有决策链运行，则以 `Debounce` 为门槛调用 `TryStartNextBatch(Debounce)`。无到期事件只输出 Verbose 日志，不产生任何模型调用。

### 2. 入队、合并、上限与五档调度

- **`HandleWorldEvent(Event)`**：事件总线的分发终点：
  - `PlayerSpeech`（默认 `Preempt`）：先 `EnqueueEvent()`，再尝试 `TryPreemptInFlightCall()`；若未抢占则 `TryStartNextBatch(Event.Disposition)`。
  - `PerceptionChanged` / `ActionCompleted`（默认 `Debounce`）：只 `EnqueueEvent()`，等下一个 Persona 节拍。
  - `SelfAttributeChanged`：先 `EnqueueEvent()`；档位来自监听表（区域为 `Debounce`，若未来血量行设为 `Flush`/`Preempt`，此处会走与玩家说话相同的抢占/清出触发路径）。
  - `Interrupted`：不进队列，直接走 `HandleInterrupt()`。
- **`EnqueueEvent(Event)`**：若 `Event.MergeKey` 非空，会移除队列中同键旧事件并记为 `merged / replaced`（不算丢失）；然后入队并调用 `EnforceQueueCap()`。队列超上限时，按投递档位从低到高丢弃最旧一条（记为 `dropped / queue_full`）。
- **`TryPreemptInFlightCall()`（抢占规则）**：
  - 仅在入站事件档位**恰好为 `Preempt`** 且当前有决策链在跑时触发。
  - 检查 `HasChainProducedDecision()`（即 `ToolStepCount > 0`）：如果已经产出过工具调用，说明模型已开始行动，记录 `preempt deferred` 并返回 `false`（退化为清出，等链结束）。
  - 否则（仍在第一次调用飞行中）：写决策埋点 `cancelled / preempt`、记 `NoteCancel`、`CancelInFlightCall()`、`PopPendingUserTurn()`、`RequeueActiveBatch("preempt")`（旧批次按原序放回队首，重投次数 +1）、`ResetToolLoop()`，随后立刻 `TryStartNextBatch(Preempt)` 连同新事件重开一批。
- **`HandleInterrupt()`（硬打断，`AIStop`）**：
  - 用 `TGuardValue<bool> InterruptGuard(bHandlingInterrupt, true)` 防止蓝图订阅者同步重入。
  - ① 整表摘下并清空 `EventQueue`，逐条记埋点 `dropped / interrupt`（不回队）；
  - ② 若当前有决策链在飞，记埋点 `cancelled / interrupt` 与事件 `dropped / interrupt`，`CancelInFlightCall()` + `PopPendingUserTurn()` + 丢弃 `ActiveBatch`（不回队）；
  - ③ 广播 `OnNPCInterrupted("interrupt")`（控制器立即 `ForceIdle` 停下，先停再开批，确保下一批的 `CurrentStateHint` 已是 `idle`）；
  - ④ 只带这一条 `Interrupted` 事件单独成批并立刻 `StartDecisionChain()`。

### 3. 成批、Digest、System Prompt 与转录裁剪

- **`TryStartNextBatch(TriggerThreshold)`**：
  1. 先清理队列里等待超过 `EventTtlSeconds` 的事件（记为 `dropped / ttl`）。
  2. 检查队列中是否存在档位 `>= TriggerThreshold` 的事件（没有则返回 `false`；`Piggyback` 事件因此永远不会主动开批，只随行）。
  3. 取队首最多 `MaxEventsPerBatch`（默认 8）条组成 `ActiveBatch`，盖上 `FormedAtSeconds`（埋点 `wait_ms` 的终点是**成批时刻**，不把模型往返算进队列等待），并计算本批最高档位 `ActiveBatchDisposition`。
  4. 调用 `StartDecisionChain()`。
- **`BuildBatchDigest()`**：把 `ActiveBatch` 拼成 `[事件] {"events":[{"id":"evt-0001","type":"...","payload":...,"wait_ms":...}]}`。结构化事件的 `payload` 经 `PayloadAsJson()` 展开为 JSON 对象，玩家说话保持字符串。
- **`ComposeSystemPrompt(bIsRetry)`**：每次调用现拼，由静态基底（`NPC_Persona` + `NPCActionRegistry::BuildActionPromptLines()` + 17 条协议规则 + 7 个 few-shot 示例）加上动态状态段组成：
  - `当前状态：<CurrentStateHint>`
  - `持久意图：<PersistentIntentHint>`
  - 若 `BatchHasInterrupt()`：注入「刚刚被强行打断，上一轮与待办全部作废，只承认停下」的明确提示（仅当前批次可见）
  - `最近 3 条动作：<RecentActions>`
  - `本次决策链已执行工具：<ToolStepCount> 次`
  - 若 `bIsRetry`：追加「上一次返回了空内容，这次必须输出一个 JSON 对象」提醒，让重试成为不同的调用。
- **转录裁剪（`TrimHistory` / `EnforceDecisionHistoryCount`）**：
  - `ConversationMessages` 只存成对的 `(user: digest, assistant: 原始 JSON)`。
  - **关键不变量**：assistant 必须存**原始 JSON** 而非纯台词，否则在 `response_format=json_object` 下模型会退化成持续输出空白字符（可用 `Tools/deepseek_probe.py` 复现）。
  - 每次成功决策入账时按 `MaxDecisionHistory`（K=10）裁剪；每次开链前按 `EstimateTokens()`（ASCII 4 字符 ≈ 1 token，非 ASCII 1 字符 ≈ 1 token）与 `PromptTokenBudget`（4000）从最旧整对裁起，至少保留最新一对。
  - `noop`、失败、被取消的决策链默认不进转录（`PopPendingUserTurn()` 弹回未配对的 digest）；但 `BatchMustEnterTranscript()` 对**含 `PlayerSpeech` 或 `Interrupted`** 的批次放行，即使 `noop` 也进转录。

### 4. HTTP 调用、调用代号、回调解析与决策链续行

- **`IssueRequest(OutError, bIsRetry)`**：
  - 每次调用现取 `GetLLMAPIKey()`（顺序：环境变量 `SMARTNPC_LLM_API_KEY` / `DEEPSEEK_API_KEY` / `DASHSCOPE_API_KEY` → `Config/LocalSecrets.ini` → 运行时 `SetLLMAPIKey()`）。
  - 按 `Provider` 决定端点与模型；发送 `stream=false`、`max_tokens`、`temperature`；云端模式附带 `response_format: {type:"json_object"}` 与 `thinking: {type:"disabled"}`。
  - 分配递增的 **`CallSerial = NextCallSerial++`** 并写入 `ActiveCallSerial`，通过 **`BindLambda` + `TWeakObjectPtr<UAIBrainComponent>`** 绑定回调（而非 `BindUObject`），把 `CallSerial` 一并捕获。
  - **取消时不解绑回调**：`CancelInFlightCall()` 把 `ActiveCallSerial` 置 0 后调用 `CancelRequest()`，故意不解绑回调，以便在网络层仍送来迟到响应时能命中代号校验并打出 `[Agent] drop stale llm callback` 日志，同时由 `TWeakObjectPtr` 兜住组件生命周期安全。
  - 若 `Req->ProcessRequest()` 返回 `false`，立即清掉 `PendingLLMRequest` 与 `ActiveCallSerial` 并返回 `false`，交由调用方走失败回队路径，避免状态机卡死。启动成功后递增 `ChainCallCount` 与埋点 `NoteCall()`。
- **`OnLLMHttpComplete(CallSerial, Request, Response, bConnectedSuccessfully)`**：
  1. **第一件事校验 `CallSerial != ActiveCallSerial`**：对不上立即丢弃，绝不碰 `PendingLLMRequest` 或任何状态。
  2. 记录单次往返耗时（`[LLM] rtt=...` 与埋点 `NoteRequestRtt`）。
  3. 传输 / HTTP 状态码 / 顶层 JSON 失败 → `FailActiveBatch()`（写 `error` 埋点 + 弹回 digest + 整批回队最多 `MaxEventReplays=2` 次，超限丢弃并弹错误）。
  4. 只要拿到顶层 JSON 立即调用 `RecordUsage()`（统计 `prompt_cache_hit/miss_tokens` 与费用并累加到当前链），因为无论后续内容能否解析，token 已经消耗。
  5. `ParseDecision()` 容错剥离 Markdown 围栏与外围包裹文本，解析 `noop` / `final_answer` / `tool_call`（亦兼容早期 `{action, speech}` 格式）。解析或空内容失败走 `HandleDecisionFailure()`：先在 `RetryAttempts < MaxRetries` 内带提醒重发一次，用尽再走 `FailActiveBatch()`。
  6. 决策分流：
     - `noop`：按 `BatchMustEnterTranscript()` 决定留/弹转录 → `EndDecisionChainTrace("noop")` → `ConsumeActiveBatch` → `ResetToolLoop` → `ScheduleNextBatch()`。
     - `final_answer`：`EndDecisionChainTrace("final_answer", Speech)` → `RecordDecisionInTranscript(Content)` → `ConsumeActiveBatch` → `ResetToolLoop` → `BroadcastOnGameThread(true, Speech)` → `ScheduleNextBatch()`。
     - `tool_call`：递增 `ToolStepCount`，检查 `MaxToolSteps` 上限与连续相同 `tool|args`（原地打转则 `AbortToolLoop()`），记入 `RecentActions`，置 `bAwaitingToolResult = true`，写入 `Decision.DecisionSerial = ActiveBatchId` 与 `Decision.Step = ToolStepCount`，广播 `OnNPCDecision`。
- **`ReportToolResult()` → `PushObservationAndContinue()`**：
  - 校验 `bToolLoopActive && bAwaitingToolResult` 以及 `Result.DecisionSerial == ActiveBatchId && Result.Step == ToolStepCount`，迟到结果直接丢弃并记 `[LLM] drop stale tool result`。
  - 把 `FToolResult` 封成 `[观察] {...}` 追加到 `LoopObservations`（最多留 4 条，不进 `ConversationMessages`），再用 `AsyncTask(ENamedThreads::GameThread, ...)` 延后一拍调用 `IssueRequest()` 续链；Lambda 捕获 `ChainBatchId`，若这一拍之间发生了 `AIStop` 换批，则直接丢弃续链（`drop stale chain continuation`）。
- **`ScheduleNextBatch()`**：链结束后延后一拍检查 `EventQueue`；只有队列最高档位 `>= Flush` 时才立刻开下一批（并以队列最高档作门槛），只剩 `Debounce` / `Piggyback` 时留给 Persona 节拍。

### 5. 埋点集成（每条链一行、每条事件一行）

- **`BeginDecisionChainTrace()` / `EndDecisionChainTrace(Outcome, Output)`**：用 `bChainTraceActive` 守卫保证每条决策链最多落盘一行 `decisions_*.csv`（结局为 `final_answer` / `noop` / `error` / `aborted` / `cancelled` / `no_key`）。
- **`TraceEventEnd(Item, Outcome, Reason)`**：事件入队不写，只在生命结束（`consumed` / `merged` / `dropped`）时写一行 `events_*.csv`。

---

## 五、周边协作者速查

| 组件 / 子系统 | 源码位置 | 职责 |
|---|---|---|
| 事件总线 & 退化开关 | `Source/SmartNPC/{Public,Private}/SmartNPCEventBus.*` | 五类事件表、定向发布、`SmartNPC.Autonomous 0|1` |
| 调度参数设置 | `Source/SmartNPC/{Public,Private}/SmartNPCAgentSettings.*` | 队列上限 / 批上限 / TTL / 重投 / Persona 节拍 |
| 工具注册表 & 意图映射 | `Source/SmartNPC/{Public,Private}/NPCActionRegistry.*` | 提示词、白名单、执行委托、`BuildPersistentIntentHint` |
| 自身属性监听 | `Source/SmartNPC/{Public,Private}/SmartNPCSelfAttributeWatch*.*` | 监听表 + `Region` 标签包围盒轮询（离开滞回 100 cm） |
| 猫 AI 控制器 | `Source/SmartNPC/{Public,Private}/SteampuckCatAIController.*` | 工具落地、非阻塞 `move_to` + `ActionCompleted`、感知发布、平滑转身、`ForceIdle`、`SyncObservedBehaviour` |
| 埋点与屏幕面板 | `Source/SmartNPC/{Public,Private}/SmartNPCTelemetry.*`、`SmartNPCAgentDebugWidget.*` | 懒写 CSV、按 NPC 计数、UMG 五行实时面板基类 |
| 控制台入口 | `Source/SmartNPC/SmartNPC.cpp` | `AIChat`、`AIStop`、`AIFire` |
