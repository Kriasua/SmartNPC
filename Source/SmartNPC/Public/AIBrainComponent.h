// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "SmartNPCEventBus.h"
#include "AIBrainComponent.generated.h"

class USmartNPCTelemetrySubsystem;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FOnLLMChatFinished, bool, bSuccess, FString, Message);

/** 被打断（AIStop）。参数是原因码（"interrupt"），给行为层记日志用。
 *  收到这条通知的一方只被允许做一件事：停下（走既有 idle 路径，清目标 + 写 Default），
 *  绝不启动新的行为 —— 红线是「引擎可以停，只有模型能启动新的行为」（ADR-0002）。 */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnNPCInterrupted, FString, Reason);

/** 模型来源。选中后会自动套用该来源的 BaseUrl / 模型名 / JSON 模式等默认值。 */
UENUM(BlueprintType)
enum class ELLMProvider : uint8
{
	DeepSeek   UMETA(DisplayName = "DeepSeek (cloud)"),
	LocalQwen  UMETA(DisplayName = "Local Qwen (Ollama)"),
};

USTRUCT(BlueprintType)
struct FLLMChatMessage
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System")
	FString Role;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System")
	FString Content;
};

/**
 * 模型这一次要说的话 / 要做的工具调用 / 要不要理这一批事件。
 *
 * 协议（每次决策一个 JSON）：
 *   {"type":"final_answer","text":"喵，到了。"}
 *   {"type":"tool_call","tool":"query_world"}
 *   {"type":"tool_call","tool":"move_to","args":{"target":"actor:3"}}
 *   {"type":"tool_call","tool":"follow"}
 *   {"type":"noop"}                       ← 这一批事件什么都不做
 */
USTRUCT(BlueprintType)
struct FNPCDecision
{
	GENERATED_BODY()

	/** true = 说完就结束本次决策；false = 要执行一个工具，执行完继续本次决策链。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	bool bFinalAnswer = false;

	/** true = 这一批什么都不做：不写行为树、不说话、不进转录（含玩家说话的批次例外）。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	bool bNoop = false;

	/** 工具 id（follow / patrol / combat / query_world / move_to）。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	FString ToolId;

	/** move_to 的目标 id（player:0 或 actor:N）。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	FString Target;

	/** 台词（final_answer 的 text）。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	FString Speech;

	/** 决策代号（= 批次编号，每开一条决策链换一个）。行为层回填工具结果时原样带回：
	 *  对不上当前链的上报是迟到的幽灵结果，组件直接丢弃。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	int32 DecisionSerial = 0;

	/** 这条决策是本链第几步（1 = 第一次调用出的决策）。与 DecisionSerial 一起做迟到上报校验。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	int32 Step = 0;
};

/** 工具执行结果。由行为层填写，组件负责补上 step / elapsed_ms 并组装成观察 JSON。 */
USTRUCT(BlueprintType)
struct FToolResult
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	FString ToolId;

	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	bool bOk = true;

	/** Succeeded / Started / Failed / Rejected / TimedOut（Started = 跨帧动作已经开始，完成另发事件）。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	FString Status = TEXT("Succeeded");

	/** 成功时的载荷（一段 JSON 对象文本，可为空）。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	FString ResultJson;

	/** 失败时的封闭错误码：unknown_tool / bad_args / no_target / target_not_found / ... */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	FString ErrorCode;

	/** 失败时给模型的一句中文提示，告诉它下一步怎么改。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	FString ErrorHint;

	/** 发起这次工具调用的决策代号与步数（由决策原样带回）。组件据此丢弃迟到的上报。 */
	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	int32 DecisionSerial = 0;

	UPROPERTY(BlueprintReadOnly, Category = "AI_System|LLM")
	int32 Step = 0;
};

DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnNPCDecision, FNPCDecision, Decision);

/** 调试面板上的一行队列（票 08）。纯展示用：不是事件本体，也不进模型协议。
 *  面板只认这一层，不反射组件的私有队列。 */
USTRUCT(BlueprintType)
struct FSmartNPCEventDebugLine
{
	GENERATED_BODY()

	/** 事件 id（evt-0007）：日志里的同一个 id，方便把它和 [Agent] 行对上。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	FString Id;

	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	FString Type;

	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	FString Disposition;

	/** 载荷摘要（40 字符以内，CR/LF 换成空格，保证一行放得下）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	FString PayloadSummary;

	/** 已经在队列里等了多久（秒）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	float WaitSeconds = 0.f;

	/** 回队重投次数（0 = 第一投）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	int32 Replays = 0;
};

/** 面板要的一次性快照（票 08）：队列 + 当前决策链 + 在飞调用 + 计数来源。
 *  一次取完、一次画完，面板不在 Tick 里反复问组件要零碎状态。 */
USTRUCT(BlueprintType)
struct FSmartNPCAgentDebugSnapshot
{
	GENERATED_BODY()

	/** NPC 的 Actor 名（不是 NPC_Name 属性：日志与 CSV 里用的也是 Actor 名）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	FString NpcName;

	/** 行为层回填的当前状态（patrol / follow / combat / idle ...）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	FString CurrentState;

	/** 行为层推导的持久意图（例如「正在前往 actor:3」）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	FString PersistentIntent;

	/** 在飞调用代号（`%llu` 文本：uint64 不能直接当蓝图属性）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	FString CallSerialText;

	/** 自主事件源是否开着（= `SmartNPC.Autonomous`）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	bool bAutonomous = true;

	/** 是否有一条决策链在跑。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	bool bChainActive = false;

	/** 是否已经广播工具、正在等行为层回填结果。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	bool bAwaitingTool = false;

	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	int32 ActiveBatchId = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	int32 ActiveBatchEvents = 0;

	/** 本次决策链已经执行了几个工具。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	int32 ToolSteps = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	int32 QueueCount = 0;

	/** 队列上限（来自项目设置 USmartNPCAgentSettings::MaxQueuedEvents）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	int32 QueueLimit = 0;

	/** 队列内容，按队列顺序（最早的在前）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Debug")
	TArray<FSmartNPCEventDebugLine> Queue;
};

UCLASS(ClassGroup = (Custom), meta = (BlueprintSpawnableComponent))
class SMARTNPC_API UAIBrainComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	UAIBrainComponent();

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System")
	FString NPC_Name = TEXT("NPC_01");

	/** 选择模型来源；改动它会自动填好下面的 BaseUrl / 模型名 / 开关。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM")
	ELLMProvider Provider = ELLMProvider::DeepSeek;

	/** 是否发送 DeepSeek 专有的 `thinking` 字段。本地服务器（Ollama）请关掉，否则可能 400。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM")
	bool bSendThinkingField = true;

	/** 本地模型（Ollama）的端点与模型名。Provider 选 LocalQwen 时生效，不再看上面的 BaseUrl。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM")
	FString LocalBaseUrl = TEXT("http://localhost:11434/v1");

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM")
	FString LocalModel = TEXT("qwen3:8b");

	/** OpenAI-compatible base URL (no trailing /chat/completions).
	 *  DeepSeek default; local servers (Ollama / llama.cpp) work the same way. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM")
	FString LLM_BaseUrl = TEXT("https://api.deepseek.com");

	/** LEGACY, and Transient on purpose: a key typed into the Details panel is no longer serialized,
	 *  so it can never be saved into a level (Content/__ExternalActors__/**) or a Blueprint again.
	 *  The real key is resolved per request by GetLLMAPIKey(). */
	UPROPERTY(BlueprintReadWrite, Transient, Category = "AI_System|LLM", meta = (DeprecatedProperty, DeprecationMessage = "The key is resolved at request time: set the SMARTNPC_LLM_API_KEY environment variable, fill Config/LocalSecrets.ini, or call SetLLMAPIKey()."))
	FString LLM_API_Key;

	/** Model name. `deepseek-flash` (DeepSeek-V4.1-Flash) is the cheap default;
	 *  `deepseek-v4-pro` is the stronger one. The old qwen-plus is gone.
	 *  NOTE: `deepseek-chat` / `deepseek-reasoner` were retired on 2026-07-24 and now fail. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM")
	FString LLM_Model = TEXT("deepseek-flash");

	/** 转录里保留最近多少次成功决策（K）。更旧的整对（digest + 决策）一起丢掉。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM", meta = (ClampMin = "1"))
	int32 MaxDecisionHistory = 10;

	/** prompt 的粗略 token 预算（≈4000）：超过就从最旧的决策开始丢，至少保留最新一对。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM", meta = (ClampMin = "512"))
	int32 PromptTokenBudget = 4000;

	/** 一次决策链最多允许执行几个工具（ReAct 循环上限）。3 = 查询 → 行动 → 回答。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM", meta = (ClampMin = "1", ClampMax = "6"))
	int32 MaxToolSteps = 3;

	/** 角色的自我设定。只影响语气/口吻，不影响能力清单（能力由动作注册表决定）。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM")
	FString NPC_Persona = TEXT("你是一只蒸汽朋克机械猫，住在老工厂里。用第一人称、简短口语回答，最多 40 字。");

	/** 单次回复的输出上限。JSON 输出被 token 截断就会解析失败，别设太小。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM", meta = (ClampMin = "64", ClampMax = "4096"))
	int32 MaxOutputTokens = 512;

	/** 采样温度。0 = 近乎确定（做 A/B 对比必须用 0）；0.7 左右台词更自然。
	 *  注意 0 也不等于绝对确定：GPU 浮点累加顺序不固定，同一 prompt 仍可能偶尔不同。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM", meta = (ClampMin = "0.0", ClampMax = "2.0"))
	float Temperature = 0.0f;

	/** 空内容 / 解析失败时自动重发的次数上限（0 = 不重试）。HTTP 层错误不重试，重试也没用。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM", meta = (ClampMin = "0", ClampMax = "3"))
	int32 MaxRetries = 1;

	// ---- 计费单价（元 / 百万 tokens）----
	// 默认值取官方 deepseek-flash（DeepSeek-V4.1-Flash-1017）**高峰时段**价格；
	// 空闲时段（工作日 9-12、14-18 之外，及周末假日）约为其一半。
	// 官方页：https://api-docs.deepseek.com/zh-cn/quick_start/pricing/
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|Cost")
	float PriceInputHitPerM = 0.04f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|Cost")
	float PriceInputMissPerM = 2.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|Cost")
	float PriceOutputPerM = 8.0f;

	/** 是否向 API 请求 JSON Output（response_format=json_object）。
	 *  A/B 开关：关掉时完全靠 system prompt 约束 + ParseDecision 的容错解析。 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "AI_System|LLM")
	bool bUseJSONResponseFormat = true;

	UPROPERTY(BlueprintAssignable, Category = "AI_System|LLM")
	FOnLLMChatFinished OnLLMChatFinished;

	/** 结构化决策出口：控制器订阅它去执行工具。 */
	UPROPERTY(BlueprintAssignable, Category = "AI_System|LLM")
	FOnNPCDecision OnNPCDecision;

	/** 打断出口：控制器订阅它，把「停」落到行为树上（ForceIdle）。
	 *  大脑自己碰不到黑板，所以「强制 idle」由收到通知的一方执行；
	 *  引擎唯一的写行为权限就是这里 —— 停，不是启动。 */
	UPROPERTY(BlueprintAssignable, Category = "AI_System|Agent")
	FOnNPCInterrupted OnNPCInterrupted;

	UFUNCTION(BlueprintCallable, Category = "AI_System")
	void TestAILogic();

	/** 玩家说一句话 -> 把这句话作为一条「玩家说话」事件发布到世界事件总线。
	 *  这是对外的唯一请求入口：事件先入这只 NPC 的队列，何时开决策由投递档位与调度决定。 */
	UFUNCTION(BlueprintCallable, Category = "AI_System|LLM")
	void SendRequestToLLM(const FString& UserMessage);

	UFUNCTION(BlueprintCallable, Category = "AI_System|LLM")
	void ClearLLMConversation();

	/** 行为层回填工具执行结果；组件会把它变成一条 [观察] 消息并继续本次决策链。
	 *  这是 ReAct 循环的"反馈"入口。迟到的上报（DecisionSerial / Step 对不上当前链、
	 *  或当前链已经没有待回填的工具）一律丢弃 —— 落地为「幽灵工具结果」的兜底。 */
	UFUNCTION(BlueprintCallable, Category = "AI_System|LLM")
	void ReportToolResult(const FToolResult& Result);

	/** 行为层回填"当前处于什么状态"（patrol / follow / combat / idle）。
	 *  会拼进**每次**请求的 system prompt —— 否则模型只能靠猜，容易出现
	 *  "嘴上说停了、实际还在巡逻"的错位。 */
	UFUNCTION(BlueprintCallable, Category = "AI_System|LLM")
	void SetCurrentStateHint(const FString& InState);

	/** 行为层回填"我正在做什么"（由黑板状态与目标推导，例如「正在前往 actor:3」）。
	 *  与 CurrentState 不同，它跨决策保留：一次推理结束后意图不会忘。 */
	UFUNCTION(BlueprintCallable, Category = "AI_System|LLM")
	void SetPersistentIntentHint(const FString& InIntent);

	/** 当前是否有循环在进行（行为层用于判断要不要上报）。 */
	UFUNCTION(BlueprintPure, Category = "AI_System|LLM")
	bool IsToolLoopActive() const;

	/** Resolves the key for each request, in order: SMARTNPC_LLM_API_KEY / DEEPSEEK_API_KEY
	 *  (legacy DASHSCOPE_API_KEY last) environment variable -> gitignored
	 *  Config/LocalSecrets.ini -> SetLLMAPIKey() override. */
	UFUNCTION(BlueprintCallable, Category = "AI_System|LLM")
	FString GetLLMAPIKey() const;

	/** Runtime-only override. Never serialized, so it dies with the session. */
	UFUNCTION(BlueprintCallable, Category = "AI_System|LLM")
	void SetLLMAPIKey(const FString& InKey);

	/** True when GetLLMAPIKey() would return something. Useful for gating calls from Blueprint. */
	UFUNCTION(BlueprintCallable, Category = "AI_System|LLM")
	bool HasLLMAPIKey() const;

	/** 本次会话累计花费（元）。M2-2 量化用。 */
	UFUNCTION(BlueprintCallable, Category = "AI_System|Cost")
	double GetSessionCostYuan() const;

	/** 本次会话累计 tokens（输入 + 输出）。 */
	UFUNCTION(BlueprintCallable, Category = "AI_System|Cost")
	int32 GetSessionTotalTokens() const;

	UFUNCTION(BlueprintCallable, Category = "AI_System|Cost")
	int32 GetSessionRequestCount() const;

	/** 一行人类可读的统计，控制台/日志用。 */
	UFUNCTION(BlueprintCallable, Category = "AI_System|Cost")
	FString GetTokenStatsSummary() const;

	/** 面板快照（纯读）：队列内容与顺序、当前决策链、在飞调用、自主源开关。
	 *  只读、不产生模型调用；C++ 面板每个刷新周期取一次，空闲时不会留下任何开销。 */
	UFUNCTION(BlueprintPure, Category = "AI_System|Agent")
	void GetDebugSnapshot(FSmartNPCAgentDebugSnapshot& Out) const;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& Event) override;
#endif

private:
	/** 按 Provider 套用该来源的默认连接参数。 */
	void ApplyProviderDefaults();

public:
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

private:
	/** 权限边界：只有世界事件总线能把事件投进来，别处没有开决策的入口。 */
	friend class USmartNPCEventBus;

	void OnLLMHttpComplete(uint64 CallSerial, FHttpRequestPtr Request, FHttpResponsePtr Response, bool bConnectedSuccessfully);
	void BroadcastOnGameThread(bool bSuccess, const FString& Message);

	/** 入队时带的重投计数（失败 / 被抢占取消回队时 +1）。 */
	struct FQueuedEvent
	{
		FSmartNPCEvent Event;
		int32 Replays = 0;

		/** 被成批带走的时刻（世界时间秒）。埋点用：事件的「投递耗时」是入队 → 成批，
		 *  不是入队 → 整条决策链结束 —— 后者把模型往返也算进事件等待里（实测把 1.5 秒
		 *  的链记成 1549ms 等待，队列延迟就看不出来了）。回队时清零：下次成批再盖一次。 */
		double FormedAtSeconds = 0.0;
	};

	// ---- 埋点（票 08）：一条决策链一行、一条事件一行，写进 Saved/SmartNPCAgent/*.csv ----

	/** 世界的埋点子系统。没有（非 Game/PIE 世界、已拆除）时返回 nullptr：埋点一律尽力而为。 */
	USmartNPCTelemetrySubsystem* GetTelemetry() const;

	/** 一条决策链真正开始：记下开始时间、触发档位、成批后的队列深度，并把链内计数清零。
	 *  放在 StartDecisionChain 的最前面 —— 无 key / digest 失败 / 发不出调用这几条早退路径
	 *  也要各留一行（它们是「为什么没有答案」的唯一记录）。 */
	void BeginDecisionChainTrace();

	/** 结束这条链：写唯一一行决策 trace。标记只在 BeginDecisionChainTrace 里点亮，
	 *  这里第一件事就是清掉它 —— 同一条链最多一行，重复调用是空操作。
	 *  bCancelled 由 Outcome 推出来（只有 "cancelled" 算取消），不再单独传一个会跟 Outcome
	 *  打架的参数。 */
	void EndDecisionChainTrace(const FString& Outcome, const FString& Output);

	/** 一条事件的一生在这里结束（消费 / 合并 / 丢弃）时写一行。
	 *  入队时不写：只有「结束」才是能解释行为的事实。队列深度取写这一行时的深度。 */
	void TraceEventEnd(const FQueuedEvent& Item, const TCHAR* Outcome, const TCHAR* Reason) const;

	/** 事件总线的投递出口：总线把一条事件交给这只 NPC 的大脑。
	 *  普通事件只入队；开不开决策由投递档位与调度决定。
	 *  唯一例外是「被打断」：它不进队列，而是立刻清场、停下、单独开一批（见 HandleInterrupt）。 */
	void HandleWorldEvent(const FSmartNPCEvent& Event);

	/** 打断（显式入口 AIStop / 以后的 UI）：清空队列并丢弃、丢弃被打断的整批（**不回队、不重投**）、
	 *  取消在飞调用、通知行为层强制 idle，然后只带这一条事件单独开一批。
	 *  被打断的批次不进转录（被取消的推理），打断事件本身进转录（见 BatchMustEnterTranscript）。 */
	void HandleInterrupt(const FSmartNPCEvent& Event);

	/** 入队（先按合并键合并同类事件；超过队列上限时按档位从低到高丢弃最旧的一条）。 */
	void EnqueueEvent(const FSmartNPCEvent& Event);

	/** 队列超过上限时按档位从低到高丢弃最旧的一条，直到回到上限内。 */
	void EnforceQueueCap();

	/** Persona 节拍到点：把「分批」及以上档位的事件成批（检查本身不是模型调用）。 */
	void RunPersonaTick();

	/** 队列里有没有达到 Threshold 档位的事件。 */
	bool HasQueuedAtOrAbove(ESmartNPCEventDisposition Threshold) const;

	/** 队列里的最高档位（空队列返回 Piggyback）。调度器用它当门槛，日志里的 trigger= 才对得上。 */
	ESmartNPCEventDisposition HighestQueuedDisposition() const;

	/** 抢占：链还在第一次调用上飞着（还没产出过可用决策）时，杀掉调用、连带新事件重开一批。
	 *  IncomingDisposition 是触发这次检查的事件档位；低于「抢占」直接返回 false。
	 *  返回 true = 已经重开；false = 没有链 / 档位不够 / 链已经产出过决策（交给清出）。 */
	bool TryPreemptInFlightCall(ESmartNPCEventDisposition IncomingDisposition);

	/** 这条决策链有没有已经产出过能用的决策（工具调用已发出）。
	 *  抢占只在这个窗口之外生效；空内容 / 解析失败的重试不算产出。 */
	bool HasChainProducedDecision() const;

	/** 取消在飞调用：抬代号（迟到的回调会被丢弃）+ 解绑 + 取消 + 清句柄。EndPlay 与抢占共用。 */
	void CancelInFlightCall();

	/** 把当前批次的事件回队（每条重投 +1，超过 MaxEventReplays 的丢弃并记日志），返回丢弃条数。
	 *  失败与被抢占取消共用这一条路。 */
	int32 RequeueActiveBatch(const FString& Reason);

	/** 把当前批次的事件 id 拼成一行（日志用）。 */
	FString JoinActiveBatchIds() const;

	/** 空闲且队列里有达到 TriggerThreshold 档位的事件时，组成一批并开一条决策链。
	 *  玩家说话（抢占）、清出、Persona 节拍（分批）、链结束后的调度共用这一条路，
	 *  各自传「谁是这次触发的门槛」：事件自己的档位 / 队列最高档。
	 *  没有默认值 —— 门槛是行为，不该藏在默认参数里。 */
	bool TryStartNextBatch(ESmartNPCEventDisposition TriggerThreshold);

	/** 成批之后真正开链：预检 key → 拼 digest → 裁剪历史 → 把 digest 写成 user 消息 → 发请求。 */
	void StartDecisionChain();

	/** 链结束后延后一拍再开下一批（避免在 HTTP 回调 / 行为层广播的调用栈里递归）。 */
	void ScheduleNextBatch();

	/** 把当前批次写成一条 user 消息（含事件 id、类型、载荷、等待时长）。 */
	FString BuildBatchDigest() const;

	/** 这一批里有没有玩家说话（noop 的转录例外靠它）。 */
	bool BatchHasPlayerSpeech() const;

	/** 这一批里有没有打断事件（「刚被打断」的 system prompt 提示与转录例外靠它）。 */
	bool BatchHasInterrupt() const;

	/** 这一批即使以 noop 收尾也必须进转录：含玩家说话（原话不能丢）或含打断事件（票 07）。 */
	bool BatchMustEnterTranscript() const;

	/** 成功产出决策：记一行「事件消费」并清掉当前批次。 */
	void ConsumeActiveBatch(const TCHAR* Outcome);

	/** 失败：整批回队（每条事件最多重投 MaxEventReplays 次），超限丢弃并记日志。 */
	void FailActiveBatch(const FString& Reason, const FString& DropMessage);

	/** 链失败 / 纯环境 noop：把还没配对的 digest user 消息弹回，保持转录自洽。 */
	void PopPendingUserTurn();

	/** 记录一次成功决策到转录（assistant 存原始 JSON），并立刻按 K 裁到上限。 */
	void RecordDecisionInTranscript(const FString& RawJson, const TCHAR* Outcome);

	/** 只按 K（决策对数）裁剪；转录在两次链之间也不会超过 K 对。 */
	void EnforceDecisionHistoryCount();

	/** 按 K 与 token 预算裁剪历史；从最旧的整对丢起，至少保留最新一对。 */
	void TrimHistory(int32 SystemPromptTokens, int32 DigestTokens);

	/** 粗略 token 估算：ASCII 按 4 字符 ≈ 1 token，非 ASCII 按 1 字符 ≈ 1 token（偏保守）。 */
	static int32 EstimateTokens(const FString& Text);

	/** 拼 system prompt：角色 + 工具 + 协议 + 当前状态 + 持久意图 + 最近 3 条动作。 */
	FString ComposeSystemPrompt(bool bIsRetry) const;

	/** 记一条动作到「最近 3 条动作」。 */
	void PushRecentAction(const FString& Action);

	/** 最近 3 条动作的一行摘要。 */
	FString DescribeRecentActions() const;

	/** 用当前 ConversationMessages + 本次决策链的观察组包并发请求（不含"添加 digest"）。 */
	bool IssueRequest(FString& OutError, bool bIsRetry = false);

	/** 请求失败（传输层 / 解析失败）的唯一出口：先同请求重发，用完再整批回队。 */
	void HandleDecisionFailure(const FString& Reason, const FString& RawContent, const FString& FinishReason);

	/** 结束本次决策链：清空观察与计数。 */
	void ResetToolLoop();

	/** 决策链异常终止（步数用尽 / 重复调用）：整批回队；重投用尽才给玩家兜底台词。 */
	void AbortToolLoop(const TCHAR* Reason);

	/** 把一次工具结果包装成 [观察] 消息，然后继续本次决策链。 */
	void PushObservationAndContinue(const FToolResult& Result);

	TArray<FLLMChatMessage> ConversationMessages;

	/** 待处理事件队列（每只 NPC 私有）；同合并键只留最新一条，五档调度按档位成批。 */
	TArray<FQueuedEvent> EventQueue;

	/** Persona 节拍的累积时间（秒）；到 PersonaTickSeconds 就检查一次队列。 */
	float PersonaTickAccumulator = 0.f;

	/** 当前决策链正在处理的一批事件：成功即消费，失败整批回队。 */
	TArray<FQueuedEvent> ActiveBatch;

	/** 批次编号（日志用）。 */
	int32 NextBatchId = 1;
	int32 ActiveBatchId = 0;

	/** 这一批是「谁」触发的（成批门槛）与这批的最高档位 —— 埋点的 trigger / disposition 两栏。
	 *  在 TryStartNextBatch 与 HandleInterrupt 里写入，链结束那一行读它。 */
	ESmartNPCEventDisposition ActiveBatchTrigger = ESmartNPCEventDisposition::Piggyback;
	ESmartNPCEventDisposition ActiveBatchDisposition = ESmartNPCEventDisposition::Piggyback;

	/** 决策链埋点的状态。bChainTraceActive = 已经开链、还没写那一行（每条链最多一行）。 */
	bool bChainTraceActive = false;
	double ChainStartedAtSeconds = 0.0;
	int32 ChainQueueDepthAfterForm = 0;

	/** 链内累加的调用次数与 usage（调用在 IssueRequest 里 +1，usage 由 RecordUsage 累加；
	 *  被取消的调用拿不到 usage，宁可少报）。 */
	int32 ChainCallCount = 0;
	int32 ChainPromptTokens = 0;
	int32 ChainCompletionTokens = 0;
	double ChainCostYuan = 0.0;

	/** 最近 3 条动作（工具调用），每次请求拼进 system prompt。 */
	TArray<FString> RecentActions;

	/** 本次决策链内产生的 [观察] 消息；**不写入** ConversationMessages，链结束即丢弃。 */
	TArray<FLLMChatMessage> LoopObservations;

	TSharedPtr<IHttpRequest> PendingLLMRequest;

	/** 调用代号：每次真正发出请求 +1，绑定进那次回调。
	 *  被抢占取消的调用即使迟到回调，代号也对不上，直接丢弃（不碰任何状态）。 */
	uint64 NextCallSerial = 1;
	uint64 ActiveCallSerial = 0;

	/** 当前这次请求已经重试过几次；成功或发起新请求时归零。 */
	int32 RetryAttempts = 0;

	/** 本次决策链已经执行了几个工具。 */
	int32 ToolStepCount = 0;

	/** 是否有决策链在进行。 */
	bool bToolLoopActive = false;

	/** 已广播工具、正在等行为层回填结果（防止重复上报）。 */
	bool bAwaitingToolResult = false;

	/** 打断正在处理中（重入保护）：OnNPCInterrupted 的订阅者若回头发第二次打断，
	 *  内层会把外层刚成好的批次换掉 —— 那样会留下一条配不上 assistant 的 digest。 */
	bool bHandlingInterrupt = false;

	/** 上一次工具调用签名（tool + 参数），用于检测原地打转。 */
	FString LastToolSignature;

	/** 当前行为状态（由行为层回填），每次请求都会拼进 system prompt。 */
	FString CurrentStateHint;

	/** 持久意图（由行为层按黑板状态与目标推导），跨决策保留，每次请求拼进 system prompt。 */
	FString PersistentIntentHint;

	/** 本次工具开始时间（秒），用于 elapsed_ms。 */
	double ToolStartedAt = 0.0;

	/** 从响应里读 usage 并累加 token / 费用（无论后续解析成功与否，钱已经花了）。 */
	void RecordUsage(const TSharedPtr<FJsonObject>& Response);

	/** 会话级统计（先只进日志，M2 再做导出）。 */
	int32 StatOk = 0;
	int32 StatRetry = 0;
	int32 StatFail = 0;

	// ---- 计费统计 ----
	int32 SessionRequestCount = 0;
	int32 SessionPromptTokens = 0;
	int32 SessionCompletionTokens = 0;
	int32 SessionCacheHitTokens = 0;
	int32 SessionCacheMissTokens = 0;
	double SessionCostYuan = 0.0;
};
