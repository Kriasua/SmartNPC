# 聊天记录独立于大脑转录，由总线名录与只读观察驱动

**Status**: accepted (2026-11-27)

新增微信式 1v1 对话系统后，场上每个订阅了**事件总线**的带脑 Actor 都成为一名**联系人**，拥有独立的**聊天频道**。
系统里于是出现两份「对话历史」：一份是 `UAIBrainComponent` 内部喂给模型的**转录**（`ConversationMessages`），
另一份是展示给玩家的可见聊天记录。我们决定将两者彻底分离：**聊天频道**由独立的世界级子系统维护，
通过 `USmartNPCEventBus` 的活跃订阅者名录与只读事件观察（`OnEventPublished`）以及各已订阅大脑的
`OnLLMChatFinished` 驱动，绝不读取大脑内部**转录**，也不把历史寄存在 UMG 控件里。

## Decision

- **总线兼任活跃订阅者名录**：`USmartNPCEventBus` 对外提供只读订阅者列表（`GetSubscribedBrains()`）及订阅/退订广播
  （`OnReceiverRegistered` / `OnReceiverUnregistered`），同时新增只读事件观察广播 `OnEventPublished`。
  全项目发现可通信带脑 Actor 统一只认总线名录（聊天联系人列表、控制台 `AIChat` / `AIStop`、`WBP_AgentDebug::PickBrain()`
  全部切过来，不再各自用 `TActorIterator` 扫关卡）。总线仍然只管「谁订阅了」与「谁发了什么」，不参与排队、合并与调度。
- **聊天记录独立于大脑转录**：世界级聊天子系统为每个订阅过的 Actor 实例维护一个独立的**聊天频道**（面向玩家的纯文本气泡流、
  未读数、单频道上限 200 条、仅当前游戏/PIE 会话有效不落盘）。无论聊天窗口是否打开都持续采集：
  玩家发话（无论来自聊天框还是控制台 `AIChat`）与硬打断（聊天框按钮或 `AIStop`）经由 `OnEventPublished` 统一落入对应频道；
  NPC 的全部台词（含自主发言、到达汇报、打断回应）与失败提示经由 `OnLLMChatFinished` 落入频道；`noop` 静默，工具调用留在调试面板。
- **频道生命周期独立于 Actor 与控件**：控件开关或重建不丢历史；大脑裁剪 **转录** 或调用 `ClearLLMConversation()` 不影响已展示的聊天记录；
  Actor 退订或销毁后，其**联系人**转为「已离线」沉底、**聊天频道**保持只读可翻阅（禁用发送与急停），新生成的 Actor 始终以新实例身份建新频道，
  绝不按 `NPC_Name` 合并进旧离线频道。

## Considered Options

- **直接读取 `UAIBrainComponent::ConversationMessages` 渲染聊天框**：`ConversationMessages` 存的是原始 `[事件]` JSON **digest** 与原始 JSON 决策，
  受 `MaxDecisionHistory` 与 `PromptTokenBudget` 裁剪，不记录失败提示，且 `ClearLLMConversation()` 会清空它；更致命的是 Actor 销毁后组件随之消失，
  无法支持离线只读回看。否决。
- **把聊天记录直接存在 UMG 聊天窗口控件内**：窗口隐藏/未创建期间会漏掉 NPC 的自主发言和控制台 `AIChat`/`AIStop` 记录，UI 销毁重建就会丢历史；否决。
- **聊天 UI 与控制台各自写一套记录代码**：两条发话入口必然漂移脱节；改为在总线发布点加一条只读 `OnEventPublished` 观察口，所有入口天然同源。
- **Actor 销毁后立刻从联系人列表删除**：与「离线后仍能回看先前对话排查原因」的需求冲突；改为保留离线只读频道并自动沉底。

## Consequences

- `USmartNPCEventBus` 成为全局唯一的带脑 Actor 发现真相源，任意挂载 `UAIBrainComponent` 的 Actor（不限于 `ASteampunkCatNPC`）都能被聊天框与控制台精准寻址。
- 聊天记录（展示层，最多 200 条/频道）与大脑**转录**（模型上下文，按 K 与 token 预算裁剪）各自演进，互不破坏对方不变量（尤其是 `response_format=json_object` 要求转录存原始 JSON 这一硬约束不受 UI 文案影响）。
- 离线只读频道在单次会话内保留在内存里；长时间反复大量刷怪的场景若出现，后续再按需加离线频道数量上限即可。
- 调试面板 `USmartNPCAgentDebugWidget` 通过订阅聊天子系统的当前选中变更实现零蓝图连线自动联动，且点选离线联系人时不打扰它继续跟踪当前在线大脑。
