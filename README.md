# SmartNPC

> **事件驱动的 LLM Agent 指挥 NPC 行为，而不是挂在行为树上的「一问一答」聊天框。**
> Unreal Engine 5.6 + C++。传统游戏 AI（AI Perception → Blackboard → Behavior Tree → NavMesh）
> 当 NPC 的「身体」，世界事件总线 + 每 NPC 调度器 + LLM 决策链当「大脑」——慢的决策交给模型，快的执行交给行为树，空闲时零调用。

**English TL;DR** — A UE 5.6 C++ **event-driven LLM agent** where a world event bus
(`USmartNPCEventBus`) feeds typed events (player speech, perception changes, non-blocking action
completions, region watches, and hard interrupts) into per-NPC queues with a 5-level disposition
model (`Piggyback` / `Debounce` / `Flush` / `Preempt` / `Interrupt`) and a 2 s Persona tick.
Each trigger runs a bounded decision chain (`tool_call` / `final_answer` / `noop`, ≤3 steps) over
a whitelisted tool registry. **Red line (ADR-0002):** the engine may only *stop* (`ForceIdle`),
while only the model starts new behaviour. Zero LLM calls when idle; per-decision & per-event CSV
telemetry, live UMG debug panel (`WBP_AgentDebug`), and an A/B degrade switch (`SmartNPC.Autonomous`).

---

## 演示

> 📹 **录屏占位**：60–90 秒六拍一条过演示待补（完整可照跑的操作步骤、日志核对点与预期台词见
> [`Docs/演示脚本.md`](Docs/演示脚本.md)）。

**六拍主流程**（外加可选退化对比与 CSV 埋点核对）：

1. **冷启动区域反应**：玩家站在视野外不动；猫处于或巡逻走进带 `Region` 标签的区域
   （如 `Foundry`）后，下一拍 Persona 节拍触发模型自主评论一句，不切换行为状态。
2. **看见玩家**：玩家走入视野，猫平滑转向面向玩家（只转 yaw、不切状态），视觉感知事件按来源与可见性
   合并，下一拍主动打招呼。
3. **指令 + 非阻塞移动**：`AIChat "go to the sphere"` → `query_world` → `move_to` 立即返回 `Started`
   → 猫刚起步就说「这就去」，大脑随即释放为空闲，持久意图保持「正在前往目标」。
4. **途中改道（与抢占）**：趁猫还没走到，输入 `AIChat "wait, go to the cube instead"`（或快速连发两条）
   → 若前一条仍在第一次调用飞行中会被抢占取消并合批重开；旧移动当场中止并改走立方体。
5. **到达反馈**：猫抵达目标后，行为树自动回 `idle`（不再反复寻路），控制器发布 `ActionCompleted` 事件，
   猫在下一拍自己说出「到了」。
6. **硬打断**：走路或推理中输入 `AIStop` → 清空队列、丢弃在飞批次、取消调用、引擎通过唯一写权限
   `ForceIdle` 当场停下，随后模型收到打断事件并只承认停下、不续旧话题。

---

## 这个项目和「LLM 聊天 NPC」的区别

| | 聊天型 LLM NPC | 本项目（事件驱动 Agent） |
|---|---|---|
| 触发方式 | 玩家问一句才动一次（轮次模型） | **持续事件流**：玩家说话、感知变化、动作完成、区域变化、硬打断 |
| 调度与打断 | 飞行中直接挡掉或丢失新输入 | **五档投递**（搭车 / 分批 / 清出 / 抢占 / 打断）+ 2 s Persona 节拍，空闲零调用 |
| 模型输出协议 | 自然语言 | 单个 JSON 三选一：`tool_call` / `final_answer` / `noop` |
| 谁能改变 NPC 行为 | 人（蓝图硬编码）或双方向盘冲突 | **红线（ADR-0002）**：引擎只能「停」（`ForceIdle`），启动任何新行为只来自模型 |
| 走路时能不能听话 | 阻塞整轮（原阻塞最长 30 s） | **`move_to` 非阻塞**（立即返回 `Started`），到达/失败作为 `ActionCompleted` 事件回流 |
| 观测与对照 | 黑盒 | 实时 UMG 调试面板 + 决策/事件双 CSV 埋点 + `SmartNPC.Autonomous 0\|1` 退化 A/B 开关 |

---

## 架构

```
  玩家说话 (AIChat) · 视觉感知 · 动作完成 (BT) · 区域变化 (Region) · 硬打断 (AIStop)
                                      │
                                      ▼  Publish*（SmartNPC.Autonomous 仅门控感知与区域）
                      ┌────────────────────────────────────────┐
                      │  USmartNPCEventBus（世界级子系统）       │  只做发布与定向分发
                      └───────────────────┬────────────────────┘
                                          │  HandleWorldEvent（friend 唯一入口）
                                          ▼
                      ┌────────────────────────────────────────┐
                      │  UAIBrainComponent（每只 NPC 私有）     │
                      │  事件队列（合并 / 上限 32 / TTL 30s）    │
                      │  Persona 节拍（2s 检查，空闲零调用）     │
                      │  五档投递：搭车 / 分批 / 清出 / 抢占 / 打断│
                      └───────────────────┬────────────────────┘
                                          │  批次 digest：[事件] {"events":[...]}
                                          ▼
                      ┌────────────────────────────────────────┐
                      │  LLM 有界决策链（DeepSeek / 本地 Ollama）│  stream=false，≤3 步
                      │  JSON 三选一：tool_call / final / noop │  调用代号防迟到回调
                      └─────────┬────────────────────┬─────────┘
                 tool_call      │                    │  OnNPCInterrupted（仅打断）
                                ▼                    ▼
          ┌────────────────────────────────┐   ┌───────────────────────────────┐
          │ NPCActionRegistry（白名单/执行）│   │ ForceIdle（引擎唯一写行为权限） │
          │ query_world / move_to(非阻塞)   │   │ 清目标 + 写 Default           │
          │ idle / follow / patrol / combat│   └───────────────┬───────────────┘
          └─────────────┬──────────────────┘                   │
                        │ [观察] 回填链内（不进转录）             │
                        ▼                                      ▼
          ┌──────────────────────────────────────────────────────────┐
          │ Blackboard（NPCBehaviour 唯一顶部门） → Behavior Tree     │
          │ NavMesh 寻路 · 攻击/冷却 · GoTo 到达自回 idle / 上报事件   │
          └──────────────────────────────────────────────────────────┘
                                      │
                                      ▼
          USmartNPCTelemetrySubsystem（decisions_*.csv / events_*.csv）
          + USmartNPCAgentDebugWidget / WBP_AgentDebug（屏幕实时面板）
```

**六条核心设计决定**（详见 [`Docs/adr/0001-event-driven-agent.md`](Docs/adr/0001-event-driven-agent.md) 与 [`Docs/adr/0002-engine-may-stop-only-model-may-start.md`](Docs/adr/0002-engine-may-stop-only-model-may-start.md)）：

1. **事件驱动取代「轮次」模型，且空闲零调用。** 没有周期性自信号（SelfTick）；2 秒的 Persona 节拍
   只是队列检查，没有到期事件就不调用模型。自主反应来自真实世界事件（感知变化、区域进出、动作完成）。
2. **引擎可以停，只有模型能启动新的行为（ADR-0002）。** `ASteampuckCatAIController::ForceIdle()`
   （清目标 + 写 `Default`）是引擎唯一的写行为入口，由 `move_to` 失败路径与 `AIStop` 硬打断共用；
   感知只写事实与展示层转身，区域监听只发事件，绝不替模型切换行为状态。
3. **五档投递取代「优先级数字」。** 搭车 / 分批 / 清出 / 抢占 / 打断直接表达「何时成批、杀不杀在飞调用、
   丢不丢队列」。抢占只在决策链第 0 步（尚未产出任何工具调用）生效，否则退化为清出；事件表里没有默认打断，
   打断只能由显式入口（`AIStop`）触发。
4. **工具结果留在决策链内，非阻塞动作结果走事件总线。** `query_world` 等即时工具通过 `ReportToolResult()`
   以 `[观察]` 回填当条链（不进事件队列、不进长期转录）；`move_to` 立即返回 `Started` 释放大脑，到达/失败由
   行为树上报转为 `ActionCompleted` 事件，彻底消除 30 秒走路盲窗。
5. **双重代号防「幽灵决策」。** 每次 HTTP 调用分配递增的 `CallSerial`，每次决策链与工具步带
   `DecisionSerial + Step`；被抢占或打断后迟到的 HTTP 回调与行为树/工具上报按代号丢弃。
6. **转录保持 JSON 自洽 + 动态状态注入。** `ConversationMessages` 只存成对的「事件 digest + 原始 JSON」，
   按 `MaxDecisionHistory=10` 与 `PromptTokenBudget=4000` 裁剪（`noop` 默认不进转录，含玩家说话或打断例外）；
   每次调用动态注入当前状态、持久意图、最近 3 条动作与本链已执行工具数，压制口头声称完成（verbal compliance）。

---

## 已实现

### 🔄 事件总线、调度与自主事件源
- **`USmartNPCEventBus`**（世界级 `UWorldSubsystem`，仅 Game/PIE 世界）：封闭枚举 `ESmartNPCEventType`
  （`PlayerSpeech` / `PerceptionChanged` / `ActionCompleted` / `SelfAttributeChanged` / `Interrupted`），
  定向投递给订阅的 `UAIBrainComponent`。
- **`USmartNPCAgentSettings`**（Project Settings → Game → SmartNPC Agent）：集中管理队列上限（32）、
  每批上限（8）、事件 TTL（30 s）、失败/抢占重投上限（2）与 Persona 节拍周期（2.0 s）。
- **感知事件源**：AI Perception 视觉（1500 进入 / 2000 丢失 / 90° 半角 / MaxAge 5 s）只在事实翻转时发布
  `PerceptionChanged`（`Debounce`，按被感知者路径 + 可见性合并），并在看见时按 `360°/s` 平滑转身面向玩家。
- **自身属性监听（`SmartNPCSelfAttributeWatch*`）**：监听表驱动，首批接入 `region`（每 0.25 s 轮询带 `Region`
  标签 Actor 的包围盒，离开滞回水平 +100 cm，不依赖碰撞预设），默认档位 `Debounce`，按属性 + 方向合并。

### 🧠 LLM 决策层（`UAIBrainComponent`）
- 异步 HTTP 调 OpenAI 兼容 `chat/completions`（`stream=false`，支持 `DeepSeek` 云端与 `LocalQwen` 本地 Ollama 切换）
- **有界决策链**：批次 digest（`[事件] {...}`）→ 最多 `MaxToolSteps`（默认 3）次 `tool_call` + `[观察]` → `final_answer` / `noop`
- **抢占与硬打断**：第 0 步抢占杀调用并回队重开；`AIStop` 清队列、丢弃在飞批次、取消调用、广播 `OnNPCInterrupted` 并向模型注入「刚被打断」提示
- **协议校验与容错**：JSON 容错解析、白名单工具校验、空内容/解析失败带提醒重试一次、失败整批回队最多 2 次
- **转录管理与计费**：最近 10 次成功决策 + 约 4000 prompt tokens 预算裁剪；解析 `usage`（含缓存命中/未命中）实时累计 `[Cost]`

### 🐈 执行层（传统游戏 AI）
- **工具注册表**（`NPCActionRegistry`）：提示词、白名单、执行委托与持久意图映射同源（`query_world` / `move_to` / `idle` / `follow` / `patrol` / `combat`）
- **Behavior Tree 顶层唯一门**：按 `NPCBehaviour` 分支（`Combat` / `Search` / `Follow` / `Patrol` / `GoTo`），控制器当前开局写为 `Default`（`idle`）；`SyncObservedBehaviour()` 每帧同步黑板直写的状态变化
- **非阻塞位置移动**：`move_to` 投影到导航网格并朝自身推开 `GoalOffsetCm` 后立即返回 `Started`；途中改道会放弃旧 pending 并 `RestartTree`；到达由 BT 自己回 `Default`，失败由控制器补 `ForceIdle`
- 自写 BTTask（固定巡逻点 ping-pong、随机巡逻点、随机搜索点、潜伏式攻击蒙太奇）+ 动画通知 `AttackLaserNotify` → `FireLaser()`

### ❤️ 战斗与 UI
- `UHealthComponent` + `UHealthWidgetBase` 自订阅 `WBP_HealthBar`（装在 `WBP_HUD` 中）
- 伤害链路：`FireLaser → ApplyPointDamage → Event AnyDamage → ApplyDamage → 血条`
- 世界空间台词气泡：`WBP_BubbleSpeech`（TextBlock 命名为 `SpeechText`，6 秒自动隐藏、超长截断、始终朝向相机）

### 📊 观测、埋点与退化开关
- **退化开关 `SmartNPC.Autonomous 0|1`**：置 0 关闭感知变化与区域变化两个自主事件源，保留玩家说话、动作完成与硬打断（`AIStop`），用于「自主 vs 一问一答」A/B 对比
- **埋点子系统 `USmartNPCTelemetrySubsystem`**：首次写行时懒创建 `Saved/SmartNPCAgent/decisions_<stamp>.csv`（每条决策链一行）与 `events_<stamp>.csv`（每条事件生命结束一行），每行立即 flush，UTF-8 无 BOM，按 NPC 分账
- **屏幕调试面板 `WBP_AgentDebug`**（C++ 基类 `USmartNPCAgentDebugWidget`，装入 `WBP_HUD`）：0.25 s 刷新，显示标题与自主源开关、事件队列逐条（id / 类型 / 档位 / 等待 / 重投）、状态/持久意图/调用代号、最近一条决策与会话计数
- 两个脱离 UE 的 API 探针脚本：`Tools/deepseek_probe.py`、`Tools/qwen_probe.py`

---

## 量化数据与埋点口径

事件驱动改造后，原固定 21 题脚本 `AIBench` 已按 [ADR-0001](Docs/adr/0001-event-driven-agent.md) 删除（固定题库只适用于一问一答轮次模型），改为**全会话实时埋点**（`Saved/SmartNPCAgent/` 下双 CSV）：

- **`decisions_<stamp>.csv`**（每条决策链一行）：`time,t_s,npc,batch_id,trigger,disposition,events,queue_depth,cancelled,tools,calls,latency_ms,prompt_tokens,completion_tokens,cost_yuan,outcome,output`
- **`events_<stamp>.csv`**（每条事件生命结束一行）：`time,t_s,npc,event_id,type,source,disposition,merge_key,wait_ms,replays,outcome,reason,queue_depth,payload`（其中 `wait_ms` 为入队 → 成批等待时长，不把模型往返混进队列延迟）

**事件驱动 Agent 实测口径**（UE 5.6 + DeepSeek `deepseek-flash`，高峰单价 0.04 / 2.0 / 8.0 元每百万 tokens）：

| 观测维度 | 实测表现 | 说明 |
|---|---|---|
| 空闲 60 s+ 成本 | **0 次调用 / 0 元** | 实测静置 68 s（46 拍 Persona 节拍），0 事件发布、0 模型调用、不创建空 CSV |
| 单次云端决策耗时 | **≈ 0.6 – 1.3 s** | 单步无工具决策（如打招呼、区域反应、到达播报）；实测首呼 639 ms |
| 单次决策费用 | **≈ 0.0005 – 0.002 元** | 实测单次简单决策 ~1941 tokens / 0.000499 元；含 `query_world + move_to` 的移动决策与到达播报合计多约 0.002 元 |
| 自主事件触发延迟 | **≤ 2 s 触发**（实测 ~1.2–1.4 s） | 感知 / 区域 / 到达均按 2 s Persona 节拍分批触发，加上一次模型往返即出气泡 |
| 抢占取消开销 | 取消调用不计入 `[Cost]` | 实测两连同帧 `AIChat` 触发 `preempt` 后合并成 1 批一次答完，迟到回调按代号丢弃 |

> **历史基线参考（旧轮次架构，2026-11-11）**：改造前曾在 21 条固定题库上跑过 5 轮（已退役的 `AIBench`）：
> p50 1.25–1.75 s、单次调用 1.0–1.25 s、约 1.8–2.0 次调用/条、约 2100 tokens/条、约 0.0016–0.0022 元/条、
> prompt 缓存命中率约 69%。该数据仅作旧架构基线参考；当前性能与成本均以 `Saved/SmartNPCAgent/*.csv` 为准。

---

## 本地模型评估（Ollama + Qwen3-8B）

`UAIBrainComponent` 上有 `Provider` 下拉（`DeepSeek (cloud)` / `Local Qwen (Ollama)`），
选中后由 `LocalBaseUrl` + `LocalModel`（默认 `http://localhost:11434/v1` / `qwen3:8b`）决定端点，运行时以 `Provider` 为唯一权威。
每次调用都会打印一行可核对的日志：

```
[LLM] request -> http://localhost:11434/v1 model=qwen3:8b (provider=LocalQwen)
```

**实测（12 GB 显存开发机，UE 编辑器 + PIE 同时运行）**

| 指标 | DeepSeek 云端 | 本地 Qwen3-8B |
|---|---|---|
| 单次决策延迟 | 0.6 – 1.3 s | **270 s** |
| 输出吞吐 | — | **0.44 token/s** |
| 单次决策成本 | ≈ 0.0005 – 0.002 元 | 电费（可忽略） |
| 协议遵从 | 100% | **格式正确**（`{"type":"final_answer",...}`） |
| 缓存命中 | ≈ 69% | 不适用（无缓存字段） |

**结论**：瓶颈不在架构，也不在模型能力。8B 模型约需 5–6 GB 显存，与编辑器争抢后 Ollama 退化为
CPU 推理（0.44 token/s，对比 GPU 常规 30–50 token/s），单次决策 270 秒，**不具备实时性**。
但模型本身能正确输出协议 JSON —— 说明「工具白名单 + 严格 JSON」的设计**不依赖大模型规模**。

**两个实测踩到的坑**

1. `think: false` 不能发给 Ollama 的 `/v1` 端点：它会被拼进提示词（`"say hi"` 变成 `"say hi /think"`），
   反而让模型继续思考、`content` 留空。思考开销应用 `MaxOutputTokens` 兜住。
2. Qwen3 默认开思考模式，输出先写 `reasoning` 字段；`max_tokens` 太小时 `content` 是空串，
   表现为解析失败。排查要直接看响应原文，别猜网络。

**复现**：`python Tools/qwen_probe.py --runs 3 --max-tokens 256`（脱离 Unreal 直接测本地端点）。

---

## 怎么跑

### 1. 前置
- Unreal Engine **5.6**
- Windows + Visual Studio（UE 要求的 C++ 工具链）

### 2. 生成工程文件与编译

```powershell
# 生成 .sln（改过 .Build.cs / .Target.cs 或新增源文件后必须跑）
& "C:\Program Files\Epic Games\UE_5.6\Engine\Build\BatchFiles\Build.bat" -projectfiles -project="<路径>\SmartNPC.uproject" -game -engine

# 编译编辑器目标（先退出编辑器与 Live Coding）
& "C:\Program Files\Epic Games\UE_5.6\Engine\Build\BatchFiles\Build.bat" SmartNPCEditor Win64 Development -project="<路径>\SmartNPC.uproject" -waitmutex
```

> 若 UBT 崩溃（`ArgumentException` / 退出码 `-532462766`），检查 `git config core.quotepath`：
> 默认 `true` 会把中文路径输出成 `\351\241…` 转义，UBT 误当路径分隔符。本仓库已设为 `false`。

### 3. 配置 API Key（不要填进 Details 面板）

> **不要把 Key 填进编辑器 Details 面板**。放在关卡里的 Actor 会把组件属性序列化进
> `Content/__ExternalActors__/**`，那样就进仓库了（本项目踩过一次）。Key 走两条不进仓库的路：
> 环境变量 `SMARTNPC_LLM_API_KEY`，或把 `Config/LocalSecrets.ini.example` 复制成
> `Config/LocalSecrets.ini`（已被 `.gitignore` 排除）。
> 提交前自检：`pwsh -NoProfile -ExecutionPolicy Bypass -File Tools\Check-ForSecrets.ps1`
> （可选 `git config --local core.hooksPath Tools/githooks` 装成 pre-commit 钩子）

### 4. 控制台命令（PIE 里按 `~` 打开）

| 命令 | 作用 |
|---|---|
| `AIChat "<一句话>"` | 向离玩家最近、挂着大脑的猫发布一条 `PlayerSpeech` 事件（默认档位：抢占） |
| `AIStop` | 硬打断：清空最近的猫的事件队列、丢弃在飞批次、取消调用、强制 `ForceIdle` 并让模型承认停下 |
| `SmartNPC.Autonomous 0\|1` | 退化开关（默认 `1`）：置 `0` 关闭感知变化与区域变化两个自主事件源（保留玩家说话、动作完成与硬打断），退回一问一答做 A/B |
| `AIFire` | 调试：最近的猫转身朝玩家开火一次（验证伤害与血条链路） |

> 调度参数（队列上限 32、每批上限 8、TTL 30 s、重投上限 2、Persona 节拍 2.0 s）可在
> **Project Settings → Game → SmartNPC Agent** 中调整。

### 5. 验收与演示步骤

完整六拍验收步骤（冷启动区域 → 看见玩家 → 非阻塞移动 → 途中改道 → 到达 → 硬打断）、退化 A/B 对比、
60 秒空闲零调用验证与 CSV 埋点核对，请直接按 **[`Docs/演示脚本.md`](Docs/演示脚本.md)** 逐拍执行。

---

## 代码地图

| 文件 | 职责 |
|---|---|
| `Source/SmartNPC/{Public,Private}/SmartNPCEventBus.*` | 世界级事件总线：五类封闭事件、合并键、定向分发、`SmartNPC.Autonomous` 退化开关 |
| `Source/SmartNPC/{Public,Private}/SmartNPCAgentSettings.*` | 项目设置：队列 / 批次 / TTL / 重投 / Persona 节拍参数集中配置 |
| `Source/SmartNPC/{Public,Private}/AIBrainComponent.*` | NPC 大脑：私有队列、五档调度、Persona 节拍、有界决策链、抢占/打断、转录裁剪、计费与埋点接入 |
| `Source/SmartNPC/{Public,Private}/NPCActionRegistry.*` | **工具注册表**：提示词、白名单、执行委托（`InstantState`/`Query`/`AsyncBT`）与持久意图映射同源 |
| `Source/SmartNPC/{Public,Private}/SmartNPCSelfAttributeWatch.*`、`SmartNPCSelfAttributeWatchComponent.*` | 自身属性监听表 + `Region` 标签包围盒轮询组件（离开滞回 100 cm） |
| `Source/SmartNPC/{Public,Private}/SteampuckCatAIController.*` | 感知配置与发布、平滑转身、工具落地、非阻塞 `move_to` + `ActionCompleted`、`ForceIdle`、状态同步 |
| `Source/SmartNPC/{Public,Private}/SteampunkCatNPC.*` | NPC 角色：巡逻点、`FireLaser()`、台词气泡 |
| `Source/SmartNPC/{Public,Private}/SmartNPCTelemetry.*` | 会话级埋点子系统：懒写 `decisions_*.csv` / `events_*.csv`，按 NPC 分账计数 |
| `Source/SmartNPC/{Public,Private}/SmartNPCAgentDebugWidget.*` | 屏幕调试面板 C++ 抽象基类（`WBP_AgentDebug` 父类） |
| `Source/SmartNPC/{Public,Private}/HealthComponent.*`、`HealthWidgetBase.*` | 生命值数据 + 自订阅血条 |
| `Source/SmartNPC/{Public,Private}/{FindSearchPoint,BTTask_*,NPCPlayAttackMontage}.*` | 自写 BTTask（搜索点、固定/随机巡逻点、攻击蒙太奇） |
| `Source/SmartNPC/{Public,Private}/AttackLaserNotify.*` | 动画通知 → `FireLaser()` 命中检测 |
| `Source/SmartNPC/SmartNPC.cpp` | 控制台命令：`AIChat` / `AIStop` / `AIFire` |

> 类名 `SteampuckCatAIController` 里的拼写错误是历史遗留，**它就是这个类的真名**。

---

## 我写的 vs 第三方资产

这个项目的 **C++ 代码、蓝图逻辑、UI、调试工具全部自研**；美术资源来自两个第三方包：

| 来源 | 内容 | 说明 |
|---|---|---|
| Epic Games 官方内容 | `Content/Factory_LP/`（工厂场景：建筑、道路、管道、树木） | 引擎免费示例资产 |
| Fab / 商店资产 | `Content/Sabertooth/`（猫的模型、骨骼、动画、材质、VFX） | 第三方商店资产，授权条款见其商品页 |
| **本项目自研** | 全部 C++、行为树/黑板、`WBP_HUD` / `WBP_HealthBar` / `WBP_BubbleSpeech` / `WBP_AgentDebug`、工具脚本 | — |

商店资产**不作为独立资产再分发**；如需完整运行请自备对应授权资源。

---

## 已知限制

- **无自动化测试、无 CI**：沿用「编译通过 + 具名编辑器场景（见 [`Docs/演示脚本.md`](Docs/演示脚本.md)）+ 双 CSV 核对」
- **单个 NPC 为主**：事件总线与埋点已按 NPC 分账，但多 NPC 同屏的全局调用限流与按距离分级思考尚未做
- **对话转录不持久化**：仅内存（最近 10 次成功决策 / 4000 prompt tokens 预算），超长会话裁剪早期上下文，重启清零；无长期记忆摘要
- **硬打断有损丢队列**：`AIStop` 按设计清空队列并丢弃在飞批次（「待办全部作废」）；被取消的调用若服务端已受理，客户端拿不到 usage（宁可少报）
- **区域监听为轮询实现**：每 0.25 s 扫一次 `Region` 标签 Actor，极短穿越可能漏检；新增区域直接在关卡放置带 `Region` 标签的 Actor 即可
- **`Search` 分支当前不可达**：行为树里保留了，但没有状态会进入它
- **verbal compliance 偶发**：模型偶尔在 `steps=0` 时口头声称完成（已通过状态/持久意图/工具数注入压制，非根治）
- **本地 8B 模型不具备实时性**（270 s/次），仅用于验证协议可移植性
- **默认玩家 Pawn 也是一只猫**（沿用商店示例），叙事上容易让人误以为「两只 NPC 在追」

---

## Roadmap

已完成：传统行为树猫 AI → ReAct 工具循环 → **事件驱动 Agent**（世界事件总线、每 NPC 队列与合并、
Persona 节拍、五档投递、第 0 步抢占、非阻塞 `move_to` 与 `ActionCompleted`、区域滞回监听、`AIStop`
硬打断与 ADR-0002 红线、`SmartNPC.Autonomous` 退化开关、双 CSV 埋点、`WBP_AgentDebug` 实时面板、
本地模型可切换与评测）。

下一步（按优先级）：
1. **六拍演示视频录制**：按 [`Docs/演示脚本.md`](Docs/演示脚本.md) 录制 60–90 秒演示并补进 README 顶部
2. **记忆持久化**：会话转录落盘 + 摘要压缩 + 人格配置数据驱动
3. **血量阈值监听**：在 `SmartNPCSelfAttributeWatch` 监听表里接入血量阈值行（默认档位抢占）
4. **多 NPC 调度与全局限流**：多猫同屏时的调用限流与按玩家距离分级思考
5. **UMG 聊天输入框与打断按钮**：替代控制台 `AIChat` / `AIStop`

---

## 文档

- [`GLOSSARY.md`](GLOSSARY.md) —— 事件驱动 Agent 领域词汇表（规范用词与避用词）
- [`Docs/adr/0001-event-driven-agent.md`](Docs/adr/0001-event-driven-agent.md) —— ADR-0001：世界总线 + 每 NPC 队列 + 五档投递
- [`Docs/adr/0002-engine-may-stop-only-model-may-start.md`](Docs/adr/0002-engine-may-stop-only-model-may-start.md) —— ADR-0002：引擎可以停，只有模型能启动新的行为
- [`Docs/演示脚本.md`](Docs/演示脚本.md) —— 六拍演示与编辑器验收脚本（含退化 A/B 与 CSV 核对）
- [`Docs/项目现状与路线图.md`](Docs/项目现状与路线图.md) —— 当前状态、已定决策与否决理由、路线图与变更记录
- [`Docs/AIBrainComponent详解.md`](Docs/AIBrainComponent详解.md) —— `UAIBrainComponent` 与事件驱动管道详解（面向 UE C++ 读者）
