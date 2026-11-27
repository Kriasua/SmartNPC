# CLAUDE.md

Guidance for agents working in this repository. Human-facing material lives in `README.md`
(what it is, how to run it, demo) and `Docs/` (deep dives); keep the audiences separate.

UE **5.6** C++ project, single runtime module `SmartNPC`: an **event-driven LLM agent**
(`USmartNPCEventBus` → per-NPC queue & Persona tick → `UAIBrainComponent` decision chain) paired
with a traditional perception → blackboard → behavior-tree cat AI. Vocabulary is defined in
`GLOSSARY.md`; architectural decisions live in `Docs/adr/0001-event-driven-agent.md` and
`Docs/adr/0002-engine-may-stop-only-model-may-start.md`.

## Read scope — `.gitignore` is a hard boundary, not just hygiene

**Never read, glob, or grep anything under:** `Intermediate/` `Binaries/` `Saved/`
`DerivedDataCache/` `.vs/` `.idea/` `.codegraph/` `Plugins/Developer/RiderLink/`.

Macro-expanded UE build output (`.generated.h`, `.gen.cpp`) costs tens of thousands of tokens per
file and says nothing `Source/` does not. `grep` honours `.gitignore`, but **`glob` does not** — a
bare `*` or `**/*.h` walks ~13 GB of build output. Anchor glob patterns to a subdirectory
(`Source/**/*.cpp`), never to the repo root, and never `read` a path a glob handed you. When
delegating to a subagent, repeat this ban and give it only `Source/`, `Config/`,
`Content/<subdir>/` or `Docs/` paths — never an open "explore the repo".

`memory/` and `Docs/项目规划与求职路线.md` are gitignored personal notes: read them only when asked.

## Non-negotiable invariants

- **Engine may stop, only the model may start new behaviour** (`Docs/adr/0002-engine-may-stop-only-model-may-start.md`).
  `ASteampuckCatAIController::ForceIdle()` (clear targets + write `Default`) is the engine's sole
  behaviour-writing path, shared by `move_to` failure and `AIStop` hard interrupt. Perception,
  facing turns, and region watching never write `NPCBehaviour`.
- **Events are the sole entry into the brain.** `UAIBrainComponent::HandleWorldEvent()` is private
  with `friend class USmartNPCEventBus`; `AIChat`, `AIStop`, `SendRequestToLLM()`, perception,
  action completion, and region watches all publish events through `USmartNPCEventBus`.
  Tool results are *not* events — they stay inside the active decision chain via `ReportToolResult()`.
- **No credential may reach a serialized asset.** A key typed into a Details panel is saved into
  placed-actor data under `Content/__ExternalActors__/**`; that is how one was committed here.
  Keep key properties `Transient` and inject via `SMARTNPC_LLM_API_KEY` or the gitignored
  `Config/LocalSecrets.ini`. Enforced by mechanism, not intention: `Tools/Check-ForSecrets.ps1`
  (`-IncludeUntracked`, `-ScanHistory`, `-InstallHook`), installed with
  `git config --local core.hooksPath Tools/githooks`. Deleting a file or a commit is **not** a fix
  — revoke the key, because it stays in history.
- `*.generated.h` is the **last** include in a header, and is never hand-edited.
- Capture `this` in async work through `TWeakObjectPtr`; cancel in-flight HTTP in `EndPlay`.
- Latent BTTasks keep per-execution state in `NodeMemory`, never in members: node instances are
  shared by every NPC running the tree.
- Follow the UE conventions the code already uses (`U`/`F`/`b` prefixes, `TEXT("...")`, `int32`).

## Build

No test suite / lint / CI — everything goes through Unreal's tooling. Regenerate project files after
touching `.Build.cs`, `.Target.cs` or adding sources; the editor target is the usual one
(`-projectfiles` and the `SmartNPC` game target: `README.md`):

```powershell
& "C:\Program Files\Epic Games\UE_5.6\Engine\Build\BatchFiles\Build.bat" SmartNPCEditor Win64 Development -project="C:\MyResearch\UE_Projects\SmartNPC\SmartNPC.uproject" -waitmutex
```

## Git — never commit or push on your own

Do **not** run `git commit`, `git push`, `git rebase`, `git reset`, or any other command that
creates or rewrites history unless the user explicitly asks for a commit in the current turn.
Finished work stays in the working tree: report it as ready and let the user decide when to
commit. `git add` is only part of an already-approved commit.

(Standing instruction from the user, 2026-10-28: 「以后我叫你提交你才提交」.)

## Map — pointers only; the source is authoritative

- **Event bus, scheduling & settings**:
  - `Source/SmartNPC/{Public,Private}/SmartNPCEventBus.*`: `USmartNPCEventBus` (`UWorldSubsystem`,
    Game/PIE worlds only) handles publish + addressee-directed dispatch only; queueing, merging,
    and scheduling live on each NPC's `UAIBrainComponent`. Closed enum `ESmartNPCEventType`:
    `PlayerSpeech` (default `Preempt`, unmerged), `PerceptionChanged` (`Debounce`, merged by
    actor path + visible/lost), `ActionCompleted` (`Debounce`, merged by action + target id),
    `SelfAttributeChanged` (disposition from watch table; region = `Debounce`, merged by attribute
    + change direction), `Interrupted` (disposition raised to `Interrupt` **only** by
    `PublishInterrupt()`, never a table default). Also hosts CVar `SmartNPC.Autonomous 0|1`
    (`IsAgentAutonomousEnabled()`), which gates only the two autonomous sources (perception and
    region watch) without affecting blackboard facts, facing turns, or `PlayerSpeech` /
    `ActionCompleted` / `Interrupted` events.
  - `Source/SmartNPC/{Public,Private}/SmartNPCAgentSettings.*`: `USmartNPCAgentSettings`
    (`UDeveloperSettings`, Project Settings → Game → SmartNPC Agent): `MaxQueuedEvents=32`,
    `MaxEventsPerBatch=8`, `EventTtlSeconds=30`, `MaxEventReplays=2`, `PersonaTickSeconds=2.0`.
  - `Source/SmartNPC/{Public,Private}/SmartNPCSelfAttributeWatch.*` +
    `SmartNPCSelfAttributeWatchComponent.*`: watch table (first row: `region`, `InOutHysteresis`,
    `Debounce`, `ExitHysteresisCm=100`). Component lives on `ASteampuckCatAIController` (not the
    Pawn, because the player pawn can be the same cat Blueprint) and polls `Region`-tagged actors
    every `0.25s` by bounding box (no overlap dependency).
- **LLM brain** `Source/SmartNPC/{Public,Private}/AIBrainComponent.*`:
  subscribes to `USmartNPCEventBus` in `BeginPlay` / unsubscribes in `EndPlay`. Each NPC owns a
  private `EventQueue` and a `PersonaTickSeconds` check in `TickComponent` (zero LLM calls when
  idle; no self-tick). Five dispositions (`Piggyback` / `Debounce` / `Flush` / `Preempt` /
  `Interrupt`): highest disposition in a batch wins; `Preempt` cancels an in-flight call only when
  `ToolStepCount == 0` (requeuing the batch) and degrades to `Flush` once a tool call has been
  emitted; `Interrupt` (`HandleInterrupt`) clears the queue, drops the active batch without
  requeueing, cancels the in-flight call, broadcasts `OnNPCInterrupted` (controller → `ForceIdle`),
  and starts a single-event batch.
  **Protocol (bounded decision chain, `stream=false`):** a batch is serialized into a single
  `[事件] {"events":[...]}` user digest; every model reply is one JSON object —
  `{"type":"final_answer","text":"..."}`, `{"type":"tool_call","tool":"<id>","args":{...}}`, or
  `{"type":"noop"}`. Up to `MaxToolSteps` (default 3) tool calls per chain; tool results arrive via
  `ReportToolResult()` as `[观察] {...}` in `LoopObservations` (never persisted to transcript).
  **Transcript & guards:** `ConversationMessages` keeps the last `MaxDecisionHistory` (default 10)
  successful digest+raw-JSON pairs within `PromptTokenBudget` (default 4000 estimated tokens);
  `noop`, failed, and cancelled chains are excluded — **except** batches containing `PlayerSpeech`
  or `Interrupted`, which persist even on `noop`. Failed batches requeue up to `MaxEventReplays`
  (2) before dropping. Stale callbacks are dropped by `ActiveCallSerial` (HTTP) and
  `DecisionSerial` + `Step` (`ReportToolResult`); identical consecutive `tool|args` or exceeding
  `MaxToolSteps` aborts the chain. System prompt dynamically injects `当前状态`, `持久意图`,
  `最近 3 条动作`, `本次决策链已执行工具`, and (for interrupt batches) an explicit interrupt notice.
  Supports `Provider` switch (`DeepSeek` / `LocalQwen`); key resolves per call via `GetLLMAPIKey()`
  (env var → gitignored ini → `SetLLMAPIKey()`).
  **Invariant learned the hard way:** assistant turns in `ConversationMessages` must store the
  **raw JSON**, never the spoken line — a plain-text assistant turn combined with
  `response_format=json_object` makes the model return whitespace only (17/20 requests). Reproduce
  and re-test with `Tools/deepseek_probe.py`.
- **Telemetry & debug panel**:
  - `Source/SmartNPC/{Public,Private}/SmartNPCTelemetry.*`: `USmartNPCTelemetrySubsystem`
    (`UWorldSubsystem`, Game/PIE only). Lazily opens UTF-8 (no BOM) CSV files on first write under
    `Saved/SmartNPCAgent/decisions_<stamp>.csv` (1 row/chain) and `events_<stamp>.csv` (1 row per
    event end: `consumed` / `merged` / `dropped`), flushed per row; per-NPC counters & last
    decision snapshots. (`AIBench` was removed; per-call `[Cost]` accounting remains.)
  - `Source/SmartNPC/{Public,Private}/SmartNPCAgentDebugWidget.*`: `UCLASS(Abstract)` base class
    for `Content/UI/WBP_AgentDebug` (placed in `WBP_HUD`). Five optional TextBlock bindings:
    `TitleText`, `QueueText`, `CallStatusText`, `LastDecisionText`, `StatsText`; refreshes at
    `0.25s` via `UAIBrainComponent::GetDebugSnapshot()` + `USmartNPCTelemetrySubsystem`.
- **Steampunk-cat AI** (friendly companion):
  `SteampuckCatAIController.*` (misspelled name is the real class name), `SteampunkCatNPC.*`
  (pawn, patrol points, `FireLaser()`, speech bubble), `FindSearchPoint` / `BTTask_SetPatrolLocation`
  / `BTTask_SetStillPatrolPointLoc` / `NPCPlayAttackMontage` (BTTasks), `AttackLaserNotify`
  (montage notify → `FireLaser()`). Blackboard keys (`BB_Chase`): `Target` (Vector), `SelfActor`
  (Object), `IsPlayerInSight` (Bool), `ChasingTarget` (Object), `NPCBehaviour` (Enum),
  `LastKnownLocation` (Vector), `SearchPoint` (Vector), `bShouldFollow` (Bool, **legacy — unused**),
  `TargetLocation` (Vector, used by `move_to`).
  Assets: `Content/NPC/LittleCat/{BehavierTree,BlackBoard,Enum}` (spelling as-is).
  **Who drives what:** the LLM switches top-level `NPCBehaviour` via `NPCActionRegistry` tools
  (`query_world`, `move_to` → `GoTo`, `idle` → `Default`, `follow`, `patrol`, `combat`). Initial
  blackboard write in `SteampuckCatAIController::Tick` is currently `Default` (`idle`; note the log
  line still prints `initial state = patrol`). Perception writes `IsPlayerInSight` / `LastKnownLocation`, triggers smooth
  yaw facing (`StartFacingTurn`), and (when `SmartNPC.Autonomous` is on) publishes
  `PerceptionChanged`. `SyncObservedBehaviour()` polls the blackboard every tick so BT-driven
  transitions (like `GoTo → Default`) keep `CurrentStateHint` and `PersistentIntentHint` fresh.
  **`move_to` is non-blocking & location-based:** `ApplyMoveToAction` projects/offsets the goal by
  `GoalOffsetCm`, restarts the BT when rerouting (`DropPendingMove("superseded")` + `RestartTree`),
  and immediately reports `Status=Started` so the brain frees up. When the BT finishes/fails,
  `BTTask_ReportToolResult` → `ReportPendingToolResult()` publishes `ActionCompleted`; on arrival
  the BT returns to `Default` itself, on failure the controller calls `ForceIdle("move_failed")`.
  **Action registry**: `Source/SmartNPC/{Public,Private}/NPCActionRegistry.*` is the single source
  of truth for prompt lines, tool whitelist, execution (`EToolKind`: `InstantState` / `Query` /
  `AsyncBT`), and `BuildPersistentIntentHint()`.
  **Console commands** (`Source/SmartNPC/SmartNPC.cpp`): `AIChat <text>` (publishes `PlayerSpeech`
  to nearest cat with brain), `AIStop` (publishes `Interrupted` via `PublishInterrupt`), `AIFire`
  (laser test); plus CVar `SmartNPC.Autonomous 0|1` in `SmartNPCEventBus.cpp`.
  **Health**: `UHealthComponent` (data + `OnHealthChanged` broadcast only) on the player pawn;
  `UHealthWidgetBase` (a `UUserWidget` that subscribes itself in `NativeConstruct`) drives
  `WBP_HealthBar`, which sits inside `WBP_HUD`. Damage flows
  `FireLaser → ApplyPointDamage → Event AnyDamage → ApplyDamage`.
  **Gotchas**: a derived-class parameter must not be named `Blackboard` (C4458, `AAIController` has
  that member); only the `Move To` node's `Acceptable Radius` exists now (the controller's old
  `ArriveRadius` was removed); the player pawn itself is a `BP_SteampunkCat`, so a cat inside
  `ChasingTarget` is normal; `AActor::TakeDamage` does **not** reduce health by itself; the `Search`
  branch is currently unreachable; `UE_LOG`'s verbosity argument must be a compile-time literal
  (passing a runtime `ELogVerbosity::Type` does not compile); a Blueprint BT task's `Succeeded` pin
  must be driven by an **Instance Editable** variable, not a constant checkbox — otherwise the
  success branch reports `false` while the engine says `code=Success`.
  The speech bubble is a world-space `WidgetComponent` created in `ASteampunkCatNPC`; the widget
  asset is `Content/UI/WBP_BubbleSpeech` and its text block **must be named `SpeechText`**.
  The cat Blueprint actually placed in the level is
  `Content/NPC/LittleCat/BluePrints/BP_SteampunkCatNPC.uasset` — a **same-named** asset exists under
  `Content/Sabertooth/Blueprints/`, so check the asset path before editing either one.
- Module dependencies: `Source/SmartNPC/SmartNPC.Build.cs` (includes `DeveloperSettings`, `UMG`, `HTTP`, `Json`, `AIModule`). Everything else: read the sources.
- New BTTasks belong to the same runtime module (`Public/` + `Private/`), then regenerate projects.
- `Content/` is mostly third-party (Epic's `Factory_LP`, the store's `Sabertooth`): never describe
  it as this project's own art.

## Docs

- `GLOSSARY.md` — canonical domain vocabulary (use these terms; avoid the listed synonyms).
- `Docs/adr/` — architectural decision records (`0001-event-driven-agent.md`, `0002-engine-may-stop-only-model-may-start.md`).
- `Docs/项目现状与路线图.md` — current-state and roadmap entry point: what is done, settled/rejected
  directions, telemetry口径, and changelog. Read before proposing work.
- `Docs/演示脚本.md` — six-beat editor demo & verification script (plus degrade A/B and CSV checks).
- `Docs/AIBrainComponent详解.md` — Chinese walkthrough of `UAIBrainComponent` and the event-driven
  pipeline; keep in sync when the component changes, source wins.

## Agent skills

### Issue tracker

Issues and specs live as local markdown under `.scratch/<feature>/` — no GitHub, no `gh`. See `Docs/agents/issue-tracker.md`.

### Triage labels

Five canonical roles; the label string equals the role name (`needs-triage` … `wontfix`). See `Docs/agents/triage-labels.md`.

### Domain docs

Single-context: `GLOSSARY.md` at the repo root, ADRs under `Docs/adr/`. See `Docs/agents/domain.md`.
