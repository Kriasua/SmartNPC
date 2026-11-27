
#include "AIBrainComponent.h"
#include "HttpModule.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Async/Async.h"
#include "HAL/PlatformMisc.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Paths.h"
#include "GameFramework/Pawn.h"
#include "Kismet/GameplayStatics.h"
#include "NPCActionRegistry.h"
#include "SmartNPCAgentSettings.h"
#include "SmartNPCEventBus.h"
#include "SmartNPCTelemetry.h"

namespace
{
FString NormalizeBaseUrl(const FString& InUrl)
{
	FString Url = InUrl.TrimStartAndEnd();
	while (Url.Len() > 0 && Url.EndsWith(TEXT("/")))
	{
		Url.LeftChopInline(1, EAllowShrinking::No);
	}
	return Url;
}

FString BuildChatCompletionsUrl(const FString& BaseUrl)
{
	return NormalizeBaseUrl(BaseUrl) + TEXT("/chat/completions");
}

/** Environment variables checked, in order, for the LLM API key.
 *  SMARTNPC_LLM_API_KEY is provider-neutral and wins. DEEPSEEK_API_KEY is the name the
 *  DeepSeek tooling uses. DASHSCOPE_API_KEY stays last only so an existing Qwen setup still
 *  resolves — against DeepSeek a Qwen key yields HTTP 401, which is a visible, safe failure. */
const TCHAR* GAPIKeyEnvVars[] = { TEXT("SMARTNPC_LLM_API_KEY"), TEXT("DEEPSEEK_API_KEY"), TEXT("DASHSCOPE_API_KEY") };

/** Gitignored local file that may carry the key on a dev machine: <Project>/Config/LocalSecrets.ini */
const TCHAR* GLocalSecretsSection = TEXT("SmartNPC");
const TCHAR* GLocalSecretsKeyName = TEXT("LLM_API_Key");

FString GetLocalSecretsFilePath()
{
	return FPaths::ProjectConfigDir() / TEXT("LocalSecrets.ini");
}

/** 拼 system prompt：角色设定 + 由工具注册表生成的能力清单 + 输出协议 + few-shot。
 *  每次请求现拼，所以改 NPC_Persona 立刻生效；工具清单由 NPCActionRegistry 生成。
 *  动态部分（当前状态 / 持久意图 / 最近动作 / 工具计数）由 ComposeSystemPrompt 追加。 */
FString BuildSystemPrompt(const FString& Persona)
{
	return FString::Printf(
		TEXT("%s\n\n")
		TEXT("你可以通过工具行动。每次决策只输出一个 JSON 对象，三选一：\n")
		TEXT("1) {\"type\":\"tool_call\",\"tool\":\"<工具 id>\",\"args\":{...}}\n")
		TEXT("2) {\"type\":\"final_answer\",\"text\":\"你的台词\"}\n")
		TEXT("3) {\"type\":\"noop\"}   —— 这一批事件不需要任何行动或回应时\n\n")
		TEXT("可用工具：\n")
		TEXT("%s\n")
		TEXT("规则：\n")
		TEXT("1. 只输出一个 JSON 对象，不要 Markdown 代码块，不要任何解释文字。\n")
		TEXT("2. 只能用上面列出的工具 id；args 的字段见工具说明。\n")
		TEXT("3. 以 [观察] 开头的消息是引擎返回的工具结果，不是玩家说的话。收到后必须继续输出一个 JSON。\n")
		TEXT("4. 用户消息以 [事件] 开头，是这一批事件的 digest（一个 JSON 对象）。"
			"type=PlayerSpeech 的事件，payload 才是玩家对你说的话。\n")
		TEXT("5. 需要知道周围有什么时先调用 query_world，再从返回的 nearby 里挑目标 —— 只能使用出现过的 id。\n")
		TEXT("6. 工具失败时看 error.hint 调整，不要重复完全相同的调用。\n")
		TEXT("7. 想说话或结束时用 final_answer；它表示这次决策结束。\n")
		TEXT("8. 玩家要求你做不到的事（吃饭、睡觉之类），直接用 final_answer 说明做不到，不要调用工具。\n")
		TEXT("9. 即使看不懂玩家的话，也必须输出一个 JSON 对象，不能返回空内容。\n")
		TEXT("10. 玩家让你停下、别打了、住手、等着时，用 idle 工具原地停住。"
			"只有当\"当前状态\"已经是 idle 时，才可以直接用 final_answer 回应；否则必须调工具。\n")
		TEXT("11. 绝不能在没有调用工具的情况下声称完成了动作。玩家让你去某处、做某事时，"
			"这次决策必须至少调用一次工具；复合命令（先 A 再 B）要逐个调用 move_to。"
			"例外：ActionCompleted 事件表示动作已由引擎完成，直接 final_answer 即可。\n")
		// 本地小模型（如 Qwen3-8B）会跟着玩家的语言漂移，实测中文指令会答成英文台词。
		TEXT("12. 无论玩家用什么语言说话，台词一律用中文回答。\n")
		TEXT("13. 只有确实无事可做时才用 noop；玩家对你说话时不要用 noop 回避（他明说不用回应时除外）。\n")
		TEXT("14. 感知事件（type=PerceptionChanged）不是玩家在说话，是你自己的眼睛："
			"payload.visible=true 表示你刚看见玩家（distance_m 是距离），"
			"用一句 final_answer 打招呼或评论一句即可；payload.visible=false 表示刚丢失玩家，"
			"last_location 是他最后的位置，除非你正在做别的事，否则用 noop 保持安静。"
			"同一来源的多条感知事件以最后一条为准（digest 按入队顺序排列，看 wait_ms）。"
			"感知事件不要用来切换行为状态。\n")
		TEXT("15. 动作完成事件（type=ActionCompleted）是引擎在告诉你：你刚才发起的动作结束了，"
			"不是玩家在说话。status=arrived 时用一句 final_answer 说到了，"
			"不要再 move_to 同一个目标；status=failed 时看 reason 解释哪里出了问题，"
			"可以换目标再 move_to，或 idle 停下，不要重复同一个失败调用。"
			"这类事件必须用 final_answer 回应，不要 noop。\n")
		TEXT("16. 打断事件（type=Interrupted）表示玩家刚刚强行把你叫停：被打断前的那一轮推理与"
			"所有待办全部作废。引擎已经把你停回 idle，你只要用一句 final_answer 承认停下来了 ——"
			"不要接着被打断前的话题说，不要重复被打断前做过的事，也不要再调用 idle 工具。\n")
		TEXT("17. 自身属性变化事件（type=SelfAttributeChanged）是你自己的状态变了，不是玩家在说话。"
			"payload.attribute=region 时：change=entered 表示你刚走进一块叫 name 的区域，"
			"change=left 表示你刚离开它。如果这一批里只有区域事件：entered **必须**用一句 "
			"final_answer 对这块新区域说点什么（不要 noop，不要调用工具；即使你刚离开又回来，"
			"每次 entered 都要出声）；left 用 noop 保持安静；同一批里同时有 entered 和 left "
			"说明你快速穿过，仍要用一句 final_answer 评论这次经过（不要 noop）。"
			"如果同一批里还有玩家说话等其它事件，先按那些事件的规则处理（该调工具就调工具），"
			"最后再补一句区域评论；不要因为区域事件本身调用工具或切换行为状态。\n\n")
		TEXT("示例一（直接回答）：\n")
		TEXT("用户：[事件] {\"events\":[{\"id\":\"evt-0001\",\"type\":\"PlayerSpeech\",\"payload\":\"你好呀\",\"wait_ms\":0}]}\n")
		TEXT("{\"type\":\"final_answer\",\"text\":\"喵，你好。齿轮今天转得不错。\"}\n\n")
		TEXT("示例二（先观察、再行动、再回答）：\n")
		TEXT("用户：[事件] {\"events\":[{\"id\":\"evt-0002\",\"type\":\"PlayerSpeech\",\"payload\":\"去那个球那边\",\"wait_ms\":0}]}\n")
		TEXT("{\"type\":\"tool_call\",\"tool\":\"query_world\"}\n")
		TEXT("[观察] {\"tool\":\"query_world\",\"ok\":true,\"status\":\"Succeeded\",\"step\":1,\"elapsed_ms\":9,"
			"\"result\":{\"nearby\":[{\"id\":\"actor:3\",\"name\":\"红球\",\"distance_m\":8,\"direction\":\"front\"}]}}\n")
		TEXT("{\"type\":\"tool_call\",\"tool\":\"move_to\",\"args\":{\"target\":\"actor:3\"}}\n")
		TEXT("[观察] {\"tool\":\"move_to\",\"ok\":true,\"status\":\"Started\",\"step\":2,\"elapsed_ms\":0,"
			"\"result\":{\"target\":\"actor:3\"}}\n")
		TEXT("{\"type\":\"final_answer\",\"text\":\"喵，这就去球那边。\"}\n\n")
		TEXT("示例三（这一批无事可做）：\n")
		TEXT("用户：[事件] {\"events\":[{\"id\":\"evt-0003\",\"type\":\"PlayerSpeech\",\"payload\":\"知道了，不用回答\",\"wait_ms\":0}]}\n")
		TEXT("{\"type\":\"noop\"}\n\n")
		TEXT("示例四（看见玩家：没人跟你说话，你自己打个招呼）：\n")
		TEXT("用户：[事件] {\"events\":[{\"id\":\"evt-0004\",\"type\":\"PerceptionChanged\","
			"\"payload\":{\"visible\":true,\"target\":\"player:0\",\"distance_m\":6},\"wait_ms\":900}]}\n")
		TEXT("{\"type\":\"final_answer\",\"text\":\"哟，你来啦。\"}\n\n")
		TEXT("示例五（动作完成：到了就说到了）：\n")
		TEXT("用户：[事件] {\"events\":[{\"id\":\"evt-0005\",\"type\":\"ActionCompleted\","
			"\"payload\":{\"action\":\"move_to\",\"target\":\"actor:3\",\"target_name\":\"红球\","
			"\"status\":\"arrived\",\"distance_m\":2},\"wait_ms\":900}]}\n")
		TEXT("{\"type\":\"final_answer\",\"text\":\"喵，到了。\"}\n\n")
		TEXT("示例六（被打断：只承认停下，不接旧话题）：\n")
		TEXT("用户：[事件] {\"events\":[{\"id\":\"evt-0006\",\"type\":\"Interrupted\","
			"\"payload\":{\"reason\":\"AIStop\"},\"wait_ms\":0}]}\n")
		TEXT("{\"type\":\"final_answer\",\"text\":\"喵……好，我停下了。\"}\n\n")
		TEXT("示例七（自己走进新区域：没人跟你说话，你自己评论一句）：\n")
		TEXT("用户：[事件] {\"events\":[{\"id\":\"evt-0007\",\"type\":\"SelfAttributeChanged\","
			"\"payload\":{\"attribute\":\"region\",\"name\":\"Foundry\",\"change\":\"entered\"},"
			"\"wait_ms\":300}]}\n")
		TEXT("{\"type\":\"final_answer\",\"text\":\"喵，这间铸造车间我以前没来过。\"}\n"),
		*Persona, *BuildActionPromptLines());
}

/** 把模型的一段输出解析成 FNPCDecision（final_answer 或 tool_call）。
 *  只做"结构 + 必填字段"，工具是否存在由行为层校验；失败时 OutError 给出可读原因。 */
bool ParseDecision(const FString& RawContent, FNPCDecision& OutDecision, FString& OutError)
{
	FString Json = RawContent.TrimStartAndEnd();

	// 模型偶尔会套一层 Markdown 围栏，先剥掉。
	if (Json.StartsWith(TEXT("```")))
	{
		int32 FirstNewline = INDEX_NONE;
		if (Json.FindChar(TEXT('\n'), FirstNewline))
		{
			Json = Json.RightChop(FirstNewline + 1);
		}
		int32 FenceEnd = INDEX_NONE;
		if (Json.FindLastChar(TEXT('`'), FenceEnd))
		{
			Json = Json.Left(FenceEnd);
		}
		Json.TrimStartAndEndInline();
	}

	if (Json.IsEmpty())
	{
		OutError = TEXT("empty-content");
		return false;
	}

	TSharedPtr<FJsonObject> Root;

	const auto TryDeserialize = [](const FString& Text, TSharedPtr<FJsonObject>& Out) -> bool
	{
		const TSharedRef<TJsonReader<>> CandidateReader = TJsonReaderFactory<>::Create(Text);
		return FJsonSerializer::Deserialize(CandidateReader, Out) && Out.IsValid();
	};

	if (!TryDeserialize(Json, Root))
	{
		// 关掉 JSON Output 后，模型可能输出"好的，这是结果：{...}"这类包裹文本。
		// 退一步：截取第一个 '{' 到最后一个 '}' 再试一次。
		int32 FirstBrace = INDEX_NONE;
		int32 LastBrace = INDEX_NONE;
		const bool bHasBraces = Json.FindChar(TEXT('{'), FirstBrace)
			&& Json.FindLastChar(TEXT('}'), LastBrace)
			&& LastBrace > FirstBrace;

		if (!bHasBraces || !TryDeserialize(Json.Mid(FirstBrace, LastBrace - FirstBrace + 1), Root))
		{
			OutError = TEXT("not-json");
			return false;
		}
	}

	FString Type;
	Root->TryGetStringField(TEXT("type"), Type);
	Type.TrimStartAndEndInline();

	// ---- noop：这一批什么都不做 ----
	if (Type.Equals(TEXT("noop"), ESearchCase::IgnoreCase))
	{
		OutDecision = FNPCDecision();
		OutDecision.bNoop = true;
		OutError.Reset();
		return true;
	}

	// ---- final_answer ----
	if (Type.Equals(TEXT("final_answer"), ESearchCase::IgnoreCase))
	{
		FString Text;
		if (!Root->TryGetStringField(TEXT("text"), Text))
		{
			OutError = TEXT("final_answer-missing-text");
			return false;
		}

		OutDecision = FNPCDecision();
		OutDecision.bFinalAnswer = true;
		OutDecision.Speech = Text.TrimStartAndEnd();
		OutError.Reset();
		return true;
	}

	// ---- tool_call ----
	if (Type.Equals(TEXT("tool_call"), ESearchCase::IgnoreCase))
	{
		FString ToolId;
		if (!Root->TryGetStringField(TEXT("tool"), ToolId) || ToolId.TrimStartAndEnd().IsEmpty())
		{
			OutError = TEXT("tool_call-missing-tool");
			return false;
		}

		OutDecision = FNPCDecision();
		OutDecision.bFinalAnswer = false;
		OutDecision.ToolId = ToolId.TrimStartAndEnd();

		const TSharedPtr<FJsonObject>* ArgsPtr = nullptr;
		if (Root->TryGetObjectField(TEXT("args"), ArgsPtr) && ArgsPtr && (*ArgsPtr).IsValid())
		{
			const TSharedPtr<FJsonObject>& Args = *ArgsPtr;

			FString Target;
			if (Args->TryGetStringField(TEXT("target"), Target))
			{
				OutDecision.Target = Target.TrimStartAndEnd();
			}
		}

		OutError.Reset();
		return true;
	}

	// ---- 兼容旧协议：{"action":"follow","speech":"..."} ----
	FString LegacyAction;
	if (Root->TryGetStringField(TEXT("action"), LegacyAction))
	{
		OutDecision = FNPCDecision();

		if (LegacyAction.Equals(TEXT("none"), ESearchCase::IgnoreCase))
		{
			FString Speech;
			Root->TryGetStringField(TEXT("speech"), Speech);
			OutDecision.bFinalAnswer = true;
			OutDecision.Speech = Speech.TrimStartAndEnd();
		}
		else
		{
			OutDecision.bFinalAnswer = false;
			OutDecision.ToolId = LegacyAction.TrimStartAndEnd();
		}

		OutError.Reset();
		return true;
	}

	OutError = TEXT("missing-type");
	return false;
}
}

UAIBrainComponent::UAIBrainComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
}

void UAIBrainComponent::ApplyProviderDefaults()
{
	switch (Provider)
	{
	case ELLMProvider::LocalQwen:
		LLM_BaseUrl = TEXT("http://localhost:11434/v1");
		LLM_Model = TEXT("qwen3:8b");
		bUseJSONResponseFormat = false;   // Ollama 未必支持 response_format
		bSendThinkingField = false;       // thinking 是 DeepSeek 专有字段
		break;

	case ELLMProvider::DeepSeek:
	default:
		LLM_BaseUrl = TEXT("https://api.deepseek.com");
		LLM_Model = TEXT("deepseek-flash");
		bUseJSONResponseFormat = true;
		bSendThinkingField = true;
		break;
	}
}

#if WITH_EDITOR
void UAIBrainComponent::PostEditChangeProperty(FPropertyChangedEvent& Event)
{
	Super::PostEditChangeProperty(Event);

	if (Event.GetPropertyName() == GET_MEMBER_NAME_CHECKED(UAIBrainComponent, Provider))
	{
		ApplyProviderDefaults();
	}
}
#endif

void UAIBrainComponent::BeginPlay()
{
	Super::BeginPlay();

	// 订阅世界事件总线：之后所有「让这只 NPC 想点什么」的请求都以事件形式到这里。
	if (USmartNPCEventBus* Bus = USmartNPCEventBus::Get(GetWorld()))
	{
		Bus->RegisterReceiver(this);
	}

	// 节拍周期来自项目设置（USmartNPCAgentSettings），启动时打一行方便对照日志。
	const USmartNPCAgentSettings& Settings = *GetDefault<USmartNPCAgentSettings>();
	UE_LOG(LogTemp, Warning, TEXT("[Agent] persona tick period=%.2fs (Project Settings -> SmartNPC Agent)"),
		Settings.PersonaTickSeconds);

	if (GEngine)
	{
		GEngine->AddOnScreenDebugMessage(-1, 10.f, FColor::Red, TEXT("C++ Activating!"));
	}
}

void UAIBrainComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	// 取消在飞调用；代号归零，拆除过程中迟到的回调一律丢弃。
	// 埋点在这里**故意什么都不写**：世界正在拆（或在换关卡），少一行记录远好过在拆除过程中
	// 去碰文件句柄 —— 也不会因此建出一个装满半截数据的 CSV。「一条事件一行」只记活着的时候。
	CancelInFlightCall();

	if (USmartNPCEventBus* Bus = USmartNPCEventBus::Get(GetWorld()))
	{
		Bus->UnregisterReceiver(this);
	}

	Super::EndPlay(EndPlayReason);
}

void UAIBrainComponent::CancelInFlightCall()
{
	// 抬代号：被取消这次调用的迟到回调在 OnLLMHttpComplete 里对不上代号，会被丢弃并记日志。
	// 故意**不解绑** —— 解绑会让迟到回调根本到不了代号检查，那条兜底（和它的日志）就成了摆设。
	// 生命周期由回调里的 TWeakObjectPtr 捕获兜住，所以不需要解绑。
	ActiveCallSerial = 0;

	if (PendingLLMRequest.IsValid())
	{
		PendingLLMRequest->CancelRequest();
		PendingLLMRequest.Reset();
	}
}

void UAIBrainComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	// Persona 节拍：每 PersonaTickSeconds 秒一次检查。
	// 检查本身不是模型调用 —— 队列里没有到期的「分批」事件时什么都不发生（空闲零调用）。
	const USmartNPCAgentSettings& Settings = *GetDefault<USmartNPCAgentSettings>();
	const float Period = Settings.PersonaTickSeconds;
	if (Period <= 0.f)
	{
		return;
	}

	PersonaTickAccumulator += DeltaTime;
	if (PersonaTickAccumulator < Period)
	{
		return;
	}

	// 保持相位：一帧卡了很久也只算错过了这一拍，不能补开好几批。
	PersonaTickAccumulator = FMath::Fmod(PersonaTickAccumulator, Period);
	RunPersonaTick();
}

void UAIBrainComponent::RunPersonaTick()
{
	// 决策链在跑时不开新批：链结束后由 ScheduleNextBatch 收尾（分批事件会等下一拍）。
	if (bToolLoopActive)
	{
		return;
	}

	// 门槛降到「分批」：节拍就是为了把低档事件带走。成批与否由 TryStartNextBatch 判定
	// （成批时它会打一行 trigger=Debounce），这里不再重复判一次档位。
	if (!TryStartNextBatch(ESmartNPCEventDisposition::Debounce))
	{
		// 队列空 / 只有搭车事件：这一拍什么都不做，更不会调用模型。
		UE_LOG(LogTemp, Verbose, TEXT("[Agent] persona tick t=%.2f queue=%d nothing due"),
			GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0, EventQueue.Num());
	}
}

void UAIBrainComponent::TestAILogic()
{
	if (GEngine)
	{
		GEngine->AddOnScreenDebugMessage(-1, 5.f, FColor::Cyan, FString::Printf(TEXT("NPC %s is thinking..."), *NPC_Name));
	}
}

void UAIBrainComponent::ClearLLMConversation()
{
	ConversationMessages.Reset();
	RecentActions.Reset();
}

void UAIBrainComponent::ResetToolLoop()
{
	LoopObservations.Reset();
	ToolStepCount = 0;
	bToolLoopActive = false;
	bAwaitingToolResult = false;
	LastToolSignature.Reset();
	ToolStartedAt = 0.0;
}

void UAIBrainComponent::AbortToolLoop(const TCHAR* Reason)
{
	UE_LOG(LogTemp, Warning, TEXT("[LLM] loop aborted: %s (steps=%d)"), Reason, ToolStepCount);

	// 埋点：链被异常终止（步数用尽 / 原地打转 / 续链发不出去），output 就是原因码。
	EndDecisionChainTrace(TEXT("aborted"), Reason);

	// 失败 = 整批回队等重投；重投用尽后才把兜底台词弹给玩家。
	FailActiveBatch(Reason, TEXT("（喵……想太久，先这样吧）"));
}

bool UAIBrainComponent::IsToolLoopActive() const
{
	return bToolLoopActive;
}

void UAIBrainComponent::SetCurrentStateHint(const FString& InState)
{
	CurrentStateHint = InState;
}

void UAIBrainComponent::SetPersistentIntentHint(const FString& InIntent)
{
	PersistentIntentHint = InIntent;
}

void UAIBrainComponent::ReportToolResult(const FToolResult& Result)
{
	if (!bToolLoopActive || !bAwaitingToolResult)
	{
		UE_LOG(LogTemp, Verbose, TEXT("[LLM] tool result ignored (no pending tool)"));
		return;
	}

	// 决策代号 + 步数：只接受「当前链、当前步」的回填。迟到的上报（被取消的旧链、
	// 已经换代的同一工具）在这里被拦下，不会把新链的观察弄脏。
	// 行为树跨帧完成的上报不走这条路 —— 它发的是 ActionCompleted 事件。
	if (Result.DecisionSerial != ActiveBatchId || Result.Step != ToolStepCount)
	{
		UE_LOG(LogTemp, Warning,
			TEXT("[LLM] drop stale tool result tool=%s serial=%d step=%d active_serial=%d active_step=%d"),
			*Result.ToolId, Result.DecisionSerial, Result.Step, ActiveBatchId, ToolStepCount);
		return;
	}

	bAwaitingToolResult = false;
	PushObservationAndContinue(Result);
}

void UAIBrainComponent::PushObservationAndContinue(const FToolResult& Result)
{
	const double ElapsedMs = (ToolStartedAt > 0.0)
		? (FPlatformTime::Seconds() - ToolStartedAt) * 1000.0
		: 0.0;

	TSharedPtr<FJsonObject> Envelope = MakeShared<FJsonObject>();
	Envelope->SetStringField(TEXT("tool"), Result.ToolId);
	Envelope->SetBoolField(TEXT("ok"), Result.bOk);
	Envelope->SetStringField(TEXT("status"), Result.Status);
	Envelope->SetNumberField(TEXT("step"), ToolStepCount);
	Envelope->SetNumberField(TEXT("elapsed_ms"), FMath::RoundToInt(ElapsedMs));

	if (!Result.bOk)
	{
		TSharedPtr<FJsonObject> Error = MakeShared<FJsonObject>();
		Error->SetStringField(TEXT("code"),
			Result.ErrorCode.IsEmpty() ? TEXT("failed") : Result.ErrorCode);
		if (!Result.ErrorHint.IsEmpty())
		{
			Error->SetStringField(TEXT("hint"), Result.ErrorHint);
		}
		Envelope->SetObjectField(TEXT("error"), Error);
	}

	if (!Result.ResultJson.IsEmpty())
	{
		TSharedPtr<FJsonObject> ParsedResult;
		const TSharedRef<TJsonReader<>> ResultReader = TJsonReaderFactory<>::Create(Result.ResultJson);
		if (FJsonSerializer::Deserialize(ResultReader, ParsedResult) && ParsedResult.IsValid())
		{
			Envelope->SetObjectField(TEXT("result"), ParsedResult);
		}
	}

	FString Line;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Line);
	FJsonSerializer::Serialize(Envelope.ToSharedRef(), Writer);

	LoopObservations.Add(FLLMChatMessage{TEXT("user"), FString::Printf(TEXT("[观察] %s"), *Line)});
	while (LoopObservations.Num() > 4)
	{
		LoopObservations.RemoveAt(0);
	}

	UE_LOG(LogTemp, Warning, TEXT("[LLM] observation step=%d %s"), ToolStepCount, *Line);

	// 延后一拍再请求：避免在行为层的 Broadcast 调用栈里递归发 HTTP。
	// 这一跳可能落在一次打断之后（打断会换掉批次）：旧链的续链请求不能再发，
	// 否则会给「新的」打断批次多发一次调用、把 ActiveCallSerial / PendingLLMRequest 覆盖掉。
	// 批号是唯一能区分「同一条链」的凭据 —— 抢占要求 ToolStepCount==0，产出过工具结果的链不会被抢占，
	// 所以批号不同只可能是打断换的批。
	TWeakObjectPtr<UAIBrainComponent> WeakThis(this);
	const int32 ChainBatchId = ActiveBatchId;
	AsyncTask(ENamedThreads::GameThread, [WeakThis, ChainBatchId]()
	{
		if (!WeakThis.IsValid())
		{
			return;
		}

		UAIBrainComponent* Self = WeakThis.Get();
		if (!Self->bToolLoopActive)
		{
			return;
		}

		if (Self->ActiveBatchId != ChainBatchId)
		{
			UE_LOG(LogTemp, Warning,
				TEXT("[Agent] drop stale chain continuation batch=#%d active=#%d (interrupted)"),
				ChainBatchId, Self->ActiveBatchId);
			return;
		}

		FString IssueError;
		if (!Self->IssueRequest(IssueError))
		{
			UE_LOG(LogTemp, Error, TEXT("[LLM] continue failed: %s"), *IssueError);
			Self->AbortToolLoop(TEXT("issue_failed"));
		}
	});
}

int32 UAIBrainComponent::EstimateTokens(const FString& Text)
{
	int32 AsciiChars = 0;
	int32 WideChars = 0;
	for (const TCHAR Char : Text)
	{
		if (Char < 128)
		{
			++AsciiChars;
		}
		else
		{
			++WideChars;
		}
	}

	// 粗估：ASCII 4 字符 ≈ 1 token；非 ASCII（中文/日文）1 字符 ≈ 1 token。宁可高估。
	return (AsciiChars + 3) / 4 + WideChars;
}

void UAIBrainComponent::TrimHistory(int32 SystemPromptTokens, int32 DigestTokens)
{
	const int32 MaxMessages = MaxDecisionHistory * 2;

	const auto MeasureHistoryTokens = [this]()
	{
		int32 Tokens = 0;
		for (const FLLMChatMessage& Message : ConversationMessages)
		{
			Tokens += EstimateTokens(Message.Role) + EstimateTokens(Message.Content);
		}
		return Tokens;
	};

	int32 RemovedDecisions = 0;
	while (ConversationMessages.Num() > 2)
	{
		const int32 TotalTokens = SystemPromptTokens + DigestTokens + MeasureHistoryTokens();
		const bool bOverCount = ConversationMessages.Num() > MaxMessages;
		if (!bOverCount && TotalTokens <= PromptTokenBudget)
		{
			break;
		}

		// 转录是「digest + 原始 JSON」成对的，一次丢一整对，免得历史从中间断开。
		const int32 RemoveCount = FMath::Min(2, ConversationMessages.Num());
		ConversationMessages.RemoveAt(0, RemoveCount);
		++RemovedDecisions;
	}

	if (RemovedDecisions > 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] transcript trimmed: -%d decisions, keep=%d (~%d prompt tokens)"),
			RemovedDecisions, ConversationMessages.Num() / 2,
			SystemPromptTokens + DigestTokens + MeasureHistoryTokens());
	}
}

void UAIBrainComponent::PopPendingUserTurn()
{
	if (ConversationMessages.Num() > 0 && ConversationMessages.Last().Role == TEXT("user"))
	{
		ConversationMessages.Pop(EAllowShrinking::No);
	}
}

void UAIBrainComponent::RecordDecisionInTranscript(const FString& RawJson, const TCHAR* Outcome)
{
	ConversationMessages.Add(FLLMChatMessage{TEXT("assistant"), RawJson});
	EnforceDecisionHistoryCount();

	UE_LOG(LogTemp, Warning, TEXT("[Agent] transcript +1 decision (%s) decisions=%d"),
		Outcome, ConversationMessages.Num() / 2);
}

void UAIBrainComponent::EnforceDecisionHistoryCount()
{
	const int32 MaxMessages = MaxDecisionHistory * 2;
	int32 RemovedDecisions = 0;
	while (ConversationMessages.Num() > MaxMessages)
	{
		ConversationMessages.RemoveAt(0, FMath::Min(2, ConversationMessages.Num()));
		++RemovedDecisions;
	}

	if (RemovedDecisions > 0)
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] transcript trimmed: -%d decisions (K=%d)"),
			RemovedDecisions, MaxDecisionHistory);
	}
}

void UAIBrainComponent::PushRecentAction(const FString& Action)
{
	RecentActions.Add(Action);
	while (RecentActions.Num() > 3)
	{
		RecentActions.RemoveAt(0);
	}
}

FString UAIBrainComponent::DescribeRecentActions() const
{
	if (RecentActions.Num() == 0)
	{
		return TEXT("无");
	}

	FString Result;
	for (const FString& Action : RecentActions)
	{
		if (!Result.IsEmpty())
		{
			Result += TEXT("；");
		}
		Result += Action;
	}
	return Result;
}

FString UAIBrainComponent::ComposeSystemPrompt(bool bIsRetry) const
{
	FString SystemPrompt = BuildSystemPrompt(NPC_Persona);

	// 当前状态：模型必须知道"我现在在做什么"，否则会出现"嘴上说停了、实际还在巡逻"。
	if (!CurrentStateHint.IsEmpty())
	{
		SystemPrompt += FString::Printf(
			TEXT("\n当前状态：%s（玩家要求停止时，如果这里不是 idle，你必须调用 idle 工具）\n"),
			*CurrentStateHint);
	}

	// 持久意图：跨决策保留的"我正在做什么"，由行为层按黑板状态与目标推导。
	if (!PersistentIntentHint.IsEmpty())
	{
		SystemPrompt += FString::Printf(TEXT("持久意图：%s\n"), *PersistentIntentHint);
	}

	// 打断：只在这一批含打断事件时出现。批跑完即消失，所以这条提示不会泄漏到之后的决策。
	if (BatchHasInterrupt())
	{
		SystemPrompt += TEXT(
			"\n注意：你刚刚被强行打断（玩家触发了 AIStop）：被打断前的那一轮推理与所有待办都已作废。"
			"不要接着旧话题说，也不要重复被打断前做过的事；引擎已经把你停回 idle，"
			"直接用一句 final_answer 承认停下来了（不要调用 idle 工具，不要 noop）。\n");
	}

	SystemPrompt += FString::Printf(TEXT("最近 3 条动作：%s\n"), *DescribeRecentActions());

	// 本次决策链已执行工具数：堵死"没动手却说完成了"（verbal compliance）。
	SystemPrompt += FString::Printf(
		TEXT("本次决策链已执行工具：%d 次（如果这条指令需要移动或切换状态，你必须先调用工具，不能直接声称完成）\n"),
		ToolStepCount);

	if (bIsRetry)
	{
		// 让重试成为"不同的请求"：原样重发等于重复同一个失败。
		SystemPrompt += TEXT("\n注意：上一次你返回了空内容。这次必须只输出一个 JSON 对象，不能返回空内容。\n");
	}

	return SystemPrompt;
}

void UAIBrainComponent::BroadcastOnGameThread(bool bSuccess, const FString& Message)
{
	TWeakObjectPtr<UAIBrainComponent> WeakThis(this);
	AsyncTask(ENamedThreads::GameThread, [WeakThis, bSuccess, Message]()
	{
		if (!WeakThis.IsValid())
		{
			return;
		}
		UAIBrainComponent* Self = WeakThis.Get();
		Self->OnLLMChatFinished.Broadcast(bSuccess, Message);
	});
}

FString UAIBrainComponent::GetLLMAPIKey() const
{
	// 1) Environment variable: the recommended source, and the only one that cannot be committed.
	for (const TCHAR* VarName : GAPIKeyEnvVars)
	{
		const FString FromEnv = FPlatformMisc::GetEnvironmentVariable(VarName).TrimStartAndEnd();
		if (!FromEnv.IsEmpty())
		{
			return FromEnv;
		}
	}

	// 2) Config/LocalSecrets.ini — gitignored, so a key kept here never reaches the repository.
	const FString SecretsFile = GetLocalSecretsFilePath();
	if (FPaths::FileExists(SecretsFile))
	{
		// LoadFile returns void (see ConfigCacheIni.h): it merges the file into the config cache.
		GConfig->LoadFile(SecretsFile);
		FString FromIni;
		if (GConfig->GetString(GLocalSecretsSection, GLocalSecretsKeyName, FromIni, SecretsFile))
		{
			FromIni.TrimStartAndEndInline();
			if (!FromIni.IsEmpty())
			{
				return FromIni;
			}
		}
	}

	// 3) Transient runtime override (SetLLMAPIKey, or the legacy Blueprint pin).
	return LLM_API_Key.TrimStartAndEnd();
}

void UAIBrainComponent::SetLLMAPIKey(const FString& InKey)
{
	LLM_API_Key = InKey.TrimStartAndEnd();
}

bool UAIBrainComponent::HasLLMAPIKey() const
{
	return !GetLLMAPIKey().IsEmpty();
}

void UAIBrainComponent::RecordUsage(const TSharedPtr<FJsonObject>& Response)
{
	const TSharedPtr<FJsonObject>* UsagePtr = nullptr;
	if (!Response.IsValid()
		|| !Response->TryGetObjectField(TEXT("usage"), UsagePtr)
		|| !UsagePtr || !(*UsagePtr).IsValid())
	{
		return;
	}

	double PromptTokens = 0.0;
	double CompletionTokens = 0.0;
	double HitTokens = 0.0;
	double MissTokens = 0.0;

	(*UsagePtr)->TryGetNumberField(TEXT("prompt_tokens"), PromptTokens);
	(*UsagePtr)->TryGetNumberField(TEXT("completion_tokens"), CompletionTokens);

	// DeepSeek 会给出缓存命中/未命中明细；用按位或保证两边都尝试解析。
	const bool bHasCacheDetail =
		(*UsagePtr)->TryGetNumberField(TEXT("prompt_cache_hit_tokens"), HitTokens)
		| (*UsagePtr)->TryGetNumberField(TEXT("prompt_cache_miss_tokens"), MissTokens);

	if (!bHasCacheDetail)
	{
		// 没有明细就按"全部未命中"计——宁可高估，不低估费用。
		MissTokens = PromptTokens;
	}

	const double RequestCost =
		(HitTokens / 1000000.0) * PriceInputHitPerM +
		(MissTokens / 1000000.0) * PriceInputMissPerM +
		(CompletionTokens / 1000000.0) * PriceOutputPerM;

	SessionRequestCount += 1;
	SessionPromptTokens += FMath::RoundToInt(PromptTokens);
	SessionCompletionTokens += FMath::RoundToInt(CompletionTokens);
	SessionCacheHitTokens += FMath::RoundToInt(HitTokens);
	SessionCacheMissTokens += FMath::RoundToInt(MissTokens);
	SessionCostYuan += RequestCost;

	// 埋点（票 08）：同一批数字按**决策链**再累加一份，链结束那一行才有 tokens / 费用。
	// 只在链开着时累加：链已经结束（比如 EndPlay 取消）之后迟到的响应不该记到下一条链头上。
	// 调用次数不在这里数 —— 这里只数「收到了 usage 的响应」，发出去却没回来的调用
	// （传输失败 / 被取消）也要算进 calls，所以计数在 IssueRequest 里。
	if (bChainTraceActive)
	{
		ChainPromptTokens += FMath::RoundToInt(PromptTokens);
		ChainCompletionTokens += FMath::RoundToInt(CompletionTokens);
		ChainCostYuan += RequestCost;
	}

	UE_LOG(LogTemp, Warning,
		TEXT("[Cost] in=%.0f (hit=%.0f miss=%.0f) out=%.0f | 本次 %.6f 元 | 累计 %d 次 %.0f tokens %.6f 元"),
		PromptTokens, HitTokens, MissTokens, CompletionTokens, RequestCost,
		SessionRequestCount,
		static_cast<double>(SessionPromptTokens + SessionCompletionTokens),
		SessionCostYuan);
}

double UAIBrainComponent::GetSessionCostYuan() const
{
	return SessionCostYuan;
}

int32 UAIBrainComponent::GetSessionTotalTokens() const
{
	return SessionPromptTokens + SessionCompletionTokens;
}

int32 UAIBrainComponent::GetSessionRequestCount() const
{
	return SessionRequestCount;
}

FString UAIBrainComponent::GetTokenStatsSummary() const
{
	const double AvgCost = SessionRequestCount > 0 ? SessionCostYuan / SessionRequestCount : 0.0;

	return FString::Printf(
		TEXT("requests=%d tokens=%d (in=%d hit=%d miss=%d out=%d) cost=%.6f 元 avg=%.6f 元/次"),
		SessionRequestCount, GetSessionTotalTokens(),
		SessionPromptTokens, SessionCacheHitTokens, SessionCacheMissTokens, SessionCompletionTokens,
		SessionCostYuan, AvgCost);
}

// --- LLM 往返计时（仅统计 SendRequestToLLM → OnLLMHttpComplete，不含 NPC 执行动作的时间）---
static double GLastLLMRequestStartSeconds = 0.0;
static double GLLMRttSumMs = 0.0;
static int32  GLLMRttCount = 0;

void UAIBrainComponent::SendRequestToLLM(const FString& UserMessage)
{
	const FString Trimmed = UserMessage.TrimStartAndEnd();
	if (Trimmed.IsEmpty())
	{
		BroadcastOnGameThread(false, TEXT("Input cannot be empty."));
		return;
	}

	// 入口只剩事件：这里只负责「造一条玩家说话事件 + 发布」，开决策是订阅方的事。
	UWorld* World = GetWorld();
	USmartNPCEventBus* Bus = USmartNPCEventBus::Get(World);
	if (!Bus)
	{
		BroadcastOnGameThread(false, TEXT("Event bus is not available in this world."));
		return;
	}

	// 控制台与其它模拟输入的入口都以 0 号玩家为来源。
	APawn* Speaker = World ? UGameplayStatics::GetPlayerPawn(World, 0) : nullptr;
	if (!Bus->PublishPlayerSpeech(Speaker, GetOwner(), Trimmed))
	{
		BroadcastOnGameThread(false, TEXT("Event bus dropped the request: this NPC has no subscribed brain."));
	}
}

void UAIBrainComponent::HandleWorldEvent(const FSmartNPCEvent& Event)
{
	UE_LOG(LogTemp, Log, TEXT("[Agent] event=%s received by %s"), *Event.Id, *GetName());

	switch (Event.Type)
	{
	case ESmartNPCEventType::PlayerSpeech:
		EnqueueEvent(Event);
		// 抢占：链还在第一次调用上飞着就杀掉重开（连带这条事件）；已经产出过决策
		// 或没有链在跑时，退化为清出 —— 立即开批，或等当前链结束。
		// 门槛用事件自己的档位，日志里的 trigger= 才是「谁把它叫起来的」。
		if (!TryPreemptInFlightCall(Event.Disposition))
		{
			TryStartNextBatch(Event.Disposition);
		}
		return;

	case ESmartNPCEventType::PerceptionChanged:
		// 分批：只入队，等下一个 Persona 节拍再和队列里的事件一起成批。
		EnqueueEvent(Event);
		return;

	case ESmartNPCEventType::ActionCompleted:
		// 动作完成也是分批：到达 / 失败要单独走一次推理，但它不比玩家说话紧急。
		// 决策链还在跑时先排队 —— 节拍会跳过在飞的链，链结束后的下一拍把它带走。
		EnqueueEvent(Event);
		return;

	case ESmartNPCEventType::SelfAttributeChanged:
		// 自身属性变化：档位来自监听表。区域是「分批」（只入队，等 Persona 节拍）；
		// 以后血量阈值那行可以写 Flush / Preempt —— 这里和玩家说话共用同一条触发路径，
		// 让监听表里的档位真的生效，而不是只记在事件里。
		// Interrupt 只能由显式入口抬起（AIStop），监听行不该出现它，这里也不处理。
		EnqueueEvent(Event);
		if (Event.Disposition == ESmartNPCEventDisposition::Flush
			|| Event.Disposition == ESmartNPCEventDisposition::Preempt)
		{
			if (!TryPreemptInFlightCall(Event.Disposition))
			{
				TryStartNextBatch(Event.Disposition);
			}
		}
		return;

	case ESmartNPCEventType::Interrupted:
		// 打断不排队：它清场、停下、单独开一批。语义与其余四档完全不同，所以单独一个入口。
		HandleInterrupt(Event);
		return;

	default:
		UE_LOG(LogTemp, Warning, TEXT("[Agent] event=%s has an unhandled type; dropped"), *Event.Id);
		return;
	}
}

void UAIBrainComponent::HandleInterrupt(const FSmartNPCEvent& Event)
{
	// 重入保护：OnNPCInterrupted 是 BlueprintAssignable，订阅者若在回调里同步再发一次打断，
	// 内层会把外层刚成好的批次又换掉 —— 转录里留下一条配不上 assistant 的 digest，
	// 内层那条请求也再没人跟踪。第二次打断没有额外信息（「停」是幂等的），直接丢弃。
	if (bHandlingInterrupt)
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] interrupt: re-entrant interrupt dropped event=%s"), *Event.Id);
		return;
	}
	TGuardValue<bool> InterruptGuard(bHandlingInterrupt, true);

	// 规格「五档投递 · 打断」：清空事件队列并丢弃、终止当前决策链与在飞调用，
	// 只带这一条事件单独开一批。所以它不走 EnqueueEvent / TryStartNextBatch 那条路。

	// 1) 队列清空：待办全部作废（打断是「我改主意了」，不是「等我忙完再说」）。
	//    先把队列整体摘下来再逐条处理：trace 要在队列已经空了之后写，queue_depth 才是
	//    「清空之后」的深度 —— 与其它丢弃路径「记操作之后的深度」同一口径。
	TArray<FQueuedEvent> DroppedQueueEvents;
	Swap(EventQueue, DroppedQueueEvents);
	for (const FQueuedEvent& Item : DroppedQueueEvents)
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] interrupt: drop event=%s type=%s disposition=%s"),
			*Item.Event.Id, LexToString(Item.Event.Type), LexToString(Item.Event.Disposition));
		// 埋点：被打断丢弃的事件也要留下痕迹（CSV 的 reason=interrupt 是「为什么没反应」的答案）。
		TraceEventEnd(Item, TEXT("dropped"), TEXT("interrupt"));
	}
	UE_LOG(LogTemp, Warning, TEXT("[Agent] interrupt queue cleared (dropped=%d)"), DroppedQueueEvents.Num());

	// 2) 在飞的决策链：杀调用、整批丢弃（**不回队、不重投**），并把还没配上决策的 digest
	//    从转录里弹回来 —— 被取消的推理不进转录。
	if (bToolLoopActive)
	{
		const uint64 CancelledSerial = ActiveCallSerial;
		const int32 BatchId = ActiveBatchId;
		const int32 BatchSize = ActiveBatch.Num();
		const FString BatchIds = JoinActiveBatchIds();

		// 埋点：这条链的结局是「被打断」（outcome=cancelled → bCancelled 由它推出来），
		// 外加这批事件的 trace。必须在 ActiveBatch.Reset() 之前写 —— 决策行要带事件数与批号。
		EndDecisionChainTrace(TEXT("cancelled"), TEXT("interrupt"));
		if (USmartNPCTelemetrySubsystem* Telemetry = GetTelemetry())
		{
			Telemetry->NoteCancel(GetNameSafe(GetOwner()));
		}
		for (const FQueuedEvent& Item : ActiveBatch)
		{
			TraceEventEnd(Item, TEXT("dropped"), TEXT("interrupt"));
		}

		CancelInFlightCall();
		PopPendingUserTurn();

		ActiveBatch.Reset();
		ActiveBatchId = 0;
		ResetToolLoop();

		UE_LOG(LogTemp, Warning,
			TEXT("[Agent] interrupt: cancel call serial=%llu drop batch=#%d events=%d [%s] (not requeued)"),
			CancelledSerial, BatchId, BatchSize, *BatchIds);
	}

	// 3) 引擎只被允许「停」：通知行为层走既有 idle 路径（清目标 + 写 Default）。
	//    先停再开批 —— 新一批的 system prompt 里「当前状态」必须已经是 idle。
	if (!OnNPCInterrupted.IsBound())
	{
		UE_LOG(LogTemp, Warning,
			TEXT("[Agent] interrupt: nothing listens for OnNPCInterrupted — the behavior layer was not stopped"));
	}
	OnNPCInterrupted.Broadcast(TEXT("interrupt"));

	// 4) 只带这一条事件单独开一批：不进队列（队列刚刚已经清空），所以这一批里不可能有别的。
	FQueuedEvent Queued;
	Queued.Event = Event;
	Queued.Replays = 0;
	// 埋点：打断事件是当场成批的，投递耗时≈0（口径与 TryStartNextBatch 一致）。
	Queued.FormedAtSeconds = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;

	ActiveBatch.Reset();
	ActiveBatch.Add(Queued);
	ActiveBatchId = NextBatchId++;

	// 埋点：这一批的「触发档位」与「最高档位」都是打断（单人成批）。
	ActiveBatchTrigger = Event.Disposition;
	ActiveBatchDisposition = Event.Disposition;

	UE_LOG(LogTemp, Warning,
		TEXT("[Agent] batch #%d formed events=1 trigger=%s disposition=%s [%s] queue=%d (interrupt)"),
		ActiveBatchId, LexToString(Event.Disposition), LexToString(Event.Disposition),
		*Event.Id, EventQueue.Num());

	StartDecisionChain();
}

bool UAIBrainComponent::HasChainProducedDecision() const
{
	// ToolStepCount 在「解析出一条 tool_call」时就 +1（工具可能还在跑、结果还没回来）——
	// 那就是「模型已经回过话」，杀掉会丢掉在跑的工具与已经产出的台词。
	// 空内容 / 解析失败的重试不算产出：那种链还没说出任何能用的东西，可以放心抢占。
	return ToolStepCount > 0;
}

USmartNPCTelemetrySubsystem* UAIBrainComponent::GetTelemetry() const
{
	// 埋点子系统的生命周期跟世界走，不跟组件走：走世界上下文取，取不到就当作没有埋点。
	return USmartNPCTelemetrySubsystem::Get(this);
}

void UAIBrainComponent::BeginDecisionChainTrace()
{
	bChainTraceActive = true;
	ChainStartedAtSeconds = FPlatformTime::Seconds();

	// 此刻成批已经完成：队列深度就是「这批之外还剩多少待办」。
	ChainQueueDepthAfterForm = EventQueue.Num();

	// 链内计数清零：tokens / 费用 / 调用次数按链累加，跨链不串账。
	ChainCallCount = 0;
	ChainPromptTokens = 0;
	ChainCompletionTokens = 0;
	ChainCostYuan = 0.0;
}

void UAIBrainComponent::EndDecisionChainTrace(const FString& Outcome, const FString& Output)
{
	// 一条链最多一行：标记只由 BeginDecisionChainTrace 点亮，这里第一件事就是清掉它。
	// 因此后面的失败 / 消费路径再调一次也只是空操作（「一次决策一行」由这个守卫保证）。
	if (!bChainTraceActive)
	{
		return;
	}
	bChainTraceActive = false;

	USmartNPCTelemetrySubsystem* Telemetry = GetTelemetry();
	if (!Telemetry)
	{
		return;
	}

	const double EndedAtSeconds = FPlatformTime::Seconds();

	FSmartNPCDecisionTrace Trace;
	Trace.NpcName = GetNameSafe(GetOwner());
	Trace.StartedAtSeconds = ChainStartedAtSeconds;
	Trace.EndedAtSeconds = EndedAtSeconds;
	Trace.LatencyMs = FMath::Max(0.0, EndedAtSeconds - ChainStartedAtSeconds) * 1000.0;
	Trace.BatchId = ActiveBatchId;
	Trace.Trigger = LexToString(ActiveBatchTrigger);
	Trace.BatchDisposition = LexToString(ActiveBatchDisposition);
	Trace.Outcome = Outcome;
	Trace.Output = Output;
	Trace.EventCount = ActiveBatch.Num();
	Trace.QueueDepth = ChainQueueDepthAfterForm;
	Trace.ToolCount = ToolStepCount;
	Trace.CallCount = ChainCallCount;
	// 「被取消」不再单独传参：结局字符串是唯一的真相，两者不可能互相打架。
	Trace.bCancelled = (Outcome == TEXT("cancelled"));
	Trace.PromptTokens = ChainPromptTokens;
	Trace.CompletionTokens = ChainCompletionTokens;
	Trace.CostYuan = ChainCostYuan;

	Telemetry->RecordDecision(Trace);
}

void UAIBrainComponent::TraceEventEnd(const FQueuedEvent& Item, const TCHAR* Outcome, const TCHAR* Reason) const
{
	USmartNPCTelemetrySubsystem* Telemetry = GetTelemetry();
	if (!Telemetry)
	{
		return;
	}

	FSmartNPCEventTrace Trace;
	Trace.NpcName = GetNameSafe(GetOwner());
	Trace.EventId = Item.Event.Id;
	Trace.Type = LexToString(Item.Event.Type);
	Trace.Disposition = LexToString(Item.Event.Disposition);
	Trace.MergeKey = Item.Event.MergeKey;
	Trace.Payload = Item.Event.Payload;
	Trace.EnqueuedAtSeconds = Item.Event.EnqueuedAtSeconds;
	// 「投递耗时」= 入队 → 成批。被消费的事件用成批那一刻的时间；合并 / 丢弃的事件
	// 没有成批这个时刻，就用现在（它们的生命确实到此为止）。
	const double Now = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
	Trace.EndedAtSeconds = (FCString::Strcmp(Outcome, TEXT("consumed")) == 0 && Item.FormedAtSeconds > 0.0)
		? Item.FormedAtSeconds
		: Now;
	Trace.Replays = Item.Replays;
	Trace.QueueDepth = EventQueue.Num();
	Trace.Outcome = Outcome;
	Trace.Reason = Reason;

	// Source 是弱引用：Actor 已经没了就记 <none>，事件本身仍然有据可查。
	const AActor* SourceActor = Item.Event.Source.Get();
	Trace.Source = SourceActor ? SourceActor->GetName() : FString(TEXT("<none>"));

	Telemetry->RecordEvent(Trace);
}

bool UAIBrainComponent::TryPreemptInFlightCall(ESmartNPCEventDisposition IncomingDisposition)
{
	// 只有「抢占」这一档走这条路；低档事件（分批 / 清出）按自己的节拍走。
	// 打断（Interrupt）是票 07 的事 —— 它清空队列、不回队、还要强制 idle，语义完全不同，
	// 别在这里被「>= 抢占」顺手吃掉。
	if (IncomingDisposition != ESmartNPCEventDisposition::Preempt)
	{
		return false;
	}

	if (!bToolLoopActive)
	{
		return false;   // 没有链在跑：交给 TryStartNextBatch 立刻开批（抢占等同清出）
	}

	// 抢占只在决策链的第一次调用上生效：链已经产出过决策，就等它走完（退化为清出）。
	if (HasChainProducedDecision())
	{
		UE_LOG(LogTemp, Warning,
			TEXT("[Agent] preempt deferred batch=#%d steps=%d queue=%d (chain already produced a tool call)"),
			ActiveBatchId, ToolStepCount, EventQueue.Num());
		return false;
	}

	const uint64 CancelledSerial = ActiveCallSerial;
	// 注：被取消的调用如果服务端已经收下，那部分 token 客户端拿不到，不会进 [Cost] 统计 ——
	// 取消的固有代价，宁可少报也不编造。
	UE_LOG(LogTemp, Warning, TEXT("[Agent] preempt: cancel call serial=%llu batch=#%d queue=%d"),
		CancelledSerial, ActiveBatchId, EventQueue.Num());

	// 埋点：这条链的结局是「被抢占」（outcome=cancelled → bCancelled），output=preempt。
	// CancelInFlightCall() 本身不记埋点 —— EndPlay 也走它，那里没有「取消一次调用」这件事可说。
	// 只有真的有一条在飞调用（serial != 0）时才算取消，否则只是「链还没发出调用」。
	if (CancelledSerial != 0)
	{
		EndDecisionChainTrace(TEXT("cancelled"), TEXT("preempt"));
		if (USmartNPCTelemetrySubsystem* Telemetry = GetTelemetry())
		{
			Telemetry->NoteCancel(GetNameSafe(GetOwner()));
		}
	}

	CancelInFlightCall();

	// 被取消的这一批回队（重投 +1，超限丢弃）；它已经写进转录的 digest 也要弹回来。
	PopPendingUserTurn();
	RequeueActiveBatch(TEXT("preempt"));
	ResetToolLoop();

	// 连同新手事件重开一批：与「清出」共用同一条成批路径，只是门槛是「抢占」。
	// 队列超过每批上限时，靠后的事件会留在队里等下一批（上限对所有人都一样）。
	TryStartNextBatch(ESmartNPCEventDisposition::Preempt);
	return true;
}

bool UAIBrainComponent::HasQueuedAtOrAbove(ESmartNPCEventDisposition Threshold) const
{
	return EventQueue.ContainsByPredicate(
		[Threshold](const FQueuedEvent& Item)
		{
			return Item.Event.Disposition >= Threshold;
		});
}

void UAIBrainComponent::EnqueueEvent(const FSmartNPCEvent& Event)
{
	FQueuedEvent Queued;
	Queued.Event = Event;
	Queued.Replays = 0;

	/** 被这次入队合并掉的旧事件：等整个入队操作（含队列上限）做完再记 trace，
	 *  这样 CSV 里的 queue_depth 是「操作之后」的深度。 */
	TArray<FQueuedEvent> Replaced;

	// 合并：同合并键的事件只留最新一条。被替换的那条是「被替换」，不算丢失，
	// 也不继承重投计数。放在入队口而不是成批口 —— 队列里永远只有每个键最新的那条，
	// 快速进出不会把队列塞满，digest 里也不会出现四条一模一样的「看见」。
	if (!Event.MergeKey.IsEmpty())
	{
		for (int32 Index = EventQueue.Num() - 1; Index >= 0; --Index)
		{
			if (EventQueue[Index].Event.MergeKey == Event.MergeKey)
			{
				UE_LOG(LogTemp, Warning, TEXT("[Agent] merge event=%s replaces=%s key=%s"),
					*Event.Id, *EventQueue[Index].Event.Id, *Event.MergeKey);
				Replaced.Add(EventQueue[Index]);
				EventQueue.RemoveAt(Index);
			}
		}
	}

	EventQueue.Add(Queued);

	UE_LOG(LogTemp, Warning, TEXT("[Agent] enqueue event=%s type=%s disposition=%s queue=%d"),
		*Event.Id, LexToString(Event.Type), LexToString(Event.Disposition), EventQueue.Num());

	EnforceQueueCap();

	// 埋点：被替换的事件一生到此结束（merged / replaced）。它不算丢失，所以与丢弃分开计。
	for (const FQueuedEvent& Item : Replaced)
	{
		TraceEventEnd(Item, TEXT("merged"), TEXT("replaced"));
	}
}

void UAIBrainComponent::EnforceQueueCap()
{
	const USmartNPCAgentSettings& Settings = *GetDefault<USmartNPCAgentSettings>();

	// 超限：按档位从低到高丢弃最旧的一条（同档取最先到达的）。
	while (EventQueue.Num() > Settings.MaxQueuedEvents)
	{
		int32 Victim = 0;
		for (int32 Index = 1; Index < EventQueue.Num(); ++Index)
		{
			if (EventQueue[Index].Event.Disposition < EventQueue[Victim].Event.Disposition)
			{
				Victim = Index;
			}
		}

		UE_LOG(LogTemp, Warning, TEXT("[Agent] drop event=%s reason=queue_full queue=%d disposition=%s"),
			*EventQueue[Victim].Event.Id, EventQueue.Num(), LexToString(EventQueue[Victim].Event.Disposition));

		// 埋点：队列满了被挤掉（dropped / queue_full）。先摘下来再记，深度就是挤掉之后的。
		const FQueuedEvent Dropped = EventQueue[Victim];
		EventQueue.RemoveAt(Victim);
		TraceEventEnd(Dropped, TEXT("dropped"), TEXT("queue_full"));
	}
}

FString UAIBrainComponent::JoinActiveBatchIds() const
{
	FString EventIds;
	for (const FQueuedEvent& Item : ActiveBatch)
	{
		if (!EventIds.IsEmpty())
		{
			EventIds += TEXT(",");
		}
		EventIds += Item.Event.Id;
	}
	return EventIds;
}

FString UAIBrainComponent::BuildBatchDigest() const
{
	const double Now = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;

	TSharedPtr<FJsonObject> Root = MakeShared<FJsonObject>();
	TArray<TSharedPtr<FJsonValue>> Items;
	Items.Reserve(ActiveBatch.Num());

	for (const FQueuedEvent& Item : ActiveBatch)
	{
		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("id"), Item.Event.Id);
		Entry->SetStringField(TEXT("type"), LexToString(Item.Event.Type));
		// 感知事件的载荷是结构化 JSON，在 digest 里展开成对象；玩家原话仍是字符串。
		Entry->SetField(TEXT("payload"), Item.Event.PayloadAsJson());
		Entry->SetNumberField(TEXT("wait_ms"),
			FMath::RoundToInt((Now - Item.Event.EnqueuedAtSeconds) * 1000.0));
		Items.Add(MakeShared<FJsonValueObject>(Entry));
	}

	Root->SetArrayField(TEXT("events"), Items);

	FString Json;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Json);
	if (!FJsonSerializer::Serialize(Root.ToSharedRef(), Writer))
	{
		return FString();
	}

	return FString::Printf(TEXT("[事件] %s"), *Json);
}

bool UAIBrainComponent::BatchHasPlayerSpeech() const
{
	return ActiveBatch.ContainsByPredicate(
		[](const FQueuedEvent& Item)
		{
			return Item.Event.Type == ESmartNPCEventType::PlayerSpeech;
		});
}

bool UAIBrainComponent::BatchHasInterrupt() const
{
	return ActiveBatch.ContainsByPredicate(
		[](const FQueuedEvent& Item)
		{
			return Item.Event.Type == ESmartNPCEventType::Interrupted;
		});
}

bool UAIBrainComponent::BatchMustEnterTranscript() const
{
	// 规格：noop / 被取消的推理不进转录。两个例外 —— 批次里含玩家说话（原话不能丢），
	// 或含打断事件（票 07「打断事件自己进转录」：它解释了为什么上一轮不见了）。
	return BatchHasPlayerSpeech() || BatchHasInterrupt();
}

bool UAIBrainComponent::TryStartNextBatch(ESmartNPCEventDisposition TriggerThreshold)
{
	if (bToolLoopActive)
	{
		return false;
	}

	const USmartNPCAgentSettings& Settings = *GetDefault<USmartNPCAgentSettings>();
	const double TtlSeconds = Settings.EventTtlSeconds;

	// 成批前清一遍过期事件：TTL 是「入队 → 成批」的等待上限。
	const double Now = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
	for (int32 Index = EventQueue.Num() - 1; Index >= 0; --Index)
	{
		const double AgeSeconds = Now - EventQueue[Index].Event.EnqueuedAtSeconds;
		if (TtlSeconds > 0.0 && AgeSeconds > TtlSeconds)
		{
			UE_LOG(LogTemp, Warning, TEXT("[Agent] drop event=%s reason=ttl age=%.1fs"),
				*EventQueue[Index].Event.Id, AgeSeconds);

			// 埋点：等太久过期（dropped / ttl）。这条事件的一生怕是根本没人看见。
			const FQueuedEvent Expired = EventQueue[Index];
			EventQueue.RemoveAt(Index);
			TraceEventEnd(Expired, TEXT("dropped"), TEXT("ttl"));
		}
	}

	if (EventQueue.Num() == 0)
	{
		return false;
	}

	// 只有达到门槛档位的事件才会主动开批：控制台命令走「抢占 / 清出」，
	// Persona 节拍把门槛降到「分批」；更低档（搭车）留在队列里等顺风车。
	const bool bShouldStart = HasQueuedAtOrAbove(TriggerThreshold);
	if (!bShouldStart)
	{
		return false;
	}

	const int32 BatchSize = FMath::Min(Settings.MaxEventsPerBatch, EventQueue.Num());
	ActiveBatch.Reset();
	ActiveBatch.Reserve(BatchSize);
	for (int32 Index = 0; Index < BatchSize; ++Index)
	{
		FQueuedEvent Formed = EventQueue[Index];
		// 埋点：事件的「投递耗时」到此为止 —— 之后的耗时属于决策链，不属于队列。
		Formed.FormedAtSeconds = Now;
		ActiveBatch.Add(Formed);
	}
	EventQueue.RemoveAt(0, BatchSize);

	ActiveBatchId = NextBatchId++;

	// 同一批里档位不同时按最高档处理，低档事件随行；日志把「启动门槛」和「这批的最高档」都记下来。
	ESmartNPCEventDisposition BatchDisposition = ESmartNPCEventDisposition::Piggyback;
	for (const FQueuedEvent& Item : ActiveBatch)
	{
		if (Item.Event.Disposition > BatchDisposition)
		{
			BatchDisposition = Item.Event.Disposition;
		}
	}

	UE_LOG(LogTemp, Warning, TEXT("[Agent] batch #%d formed events=%d trigger=%s disposition=%s [%s] queue=%d"),
		ActiveBatchId, ActiveBatch.Num(), LexToString(TriggerThreshold), LexToString(BatchDisposition),
		*JoinActiveBatchIds(), EventQueue.Num());

	// 埋点：把「谁触发」与「这批的最高档」留给决策链结束那一行（trigger / disposition 两栏）。
	ActiveBatchTrigger = TriggerThreshold;
	ActiveBatchDisposition = BatchDisposition;

	StartDecisionChain();
	return true;
}

void UAIBrainComponent::StartDecisionChain()
{
	if (ActiveBatch.Num() == 0)
	{
		ResetToolLoop();
		return;
	}

	// 埋点：从「一批事件被组成」起算一条决策链，并在此清零链内计数。
	// 放在最前面 —— 无 key / digest 失败 / 发不出调用这几条早退路径也要各留一行，
	// 它们是「为什么没有答案」的唯一记录。
	BeginDecisionChainTrace();

	// 预检：没有 key 就整批丢弃。旧行为是每次请求弹同一句提示，这里只弹一次并清空队列。
	if (GetLLMAPIKey().IsEmpty())
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] drop batch=#%d events=%d plus queue=%d reason=no_key"),
			ActiveBatchId, ActiveBatch.Num(), EventQueue.Num());

		// 埋点：这一批和整个队列都被丢掉（no_key），每条事件各留一行。
		for (const FQueuedEvent& Item : ActiveBatch)
		{
			TraceEventEnd(Item, TEXT("dropped"), TEXT("no_key"));
		}
		for (const FQueuedEvent& Item : EventQueue)
		{
			TraceEventEnd(Item, TEXT("dropped"), TEXT("no_key"));
		}
		EndDecisionChainTrace(TEXT("no_key"), FString());

		ActiveBatch.Reset();
		ActiveBatchId = 0;
		EventQueue.Reset();
		ResetToolLoop();
		BroadcastOnGameThread(false,
			TEXT("No LLM API key. Set the SMARTNPC_LLM_API_KEY environment variable, fill Config/LocalSecrets.ini, or call SetLLMAPIKey()."));
		return;
	}

	ResetToolLoop();

	const FString Digest = BuildBatchDigest();
	if (Digest.IsEmpty())
	{
		// 埋点：digest 都拼不出来 —— 这一批的结局是 error（整批随后回队，事件的生命还没结束）。
		EndDecisionChainTrace(TEXT("error"), TEXT("digest_failed"));
		FailActiveBatch(TEXT("digest_failed"), TEXT("（走神了：无法组装事件批次）"));
		return;
	}

	const FString SystemPrompt = ComposeSystemPrompt(false);
	TrimHistory(EstimateTokens(SystemPrompt), EstimateTokens(Digest));

	ConversationMessages.Add(FLLMChatMessage{TEXT("user"), Digest});

	bToolLoopActive = true;
	RetryAttempts = 0;

	UE_LOG(LogTemp, Warning, TEXT("[Agent] decision start batch=#%d events=%d queue=%d digest_tokens=%d"),
		ActiveBatchId, ActiveBatch.Num(), EventQueue.Num(), EstimateTokens(Digest));

	FString IssueError;
	if (!IssueRequest(IssueError))
	{
		// 埋点：调用根本没发出去（HTTP 关掉了 / 序列化失败 / key 在两次检查之间没了）。
		EndDecisionChainTrace(TEXT("error"), IssueError);
		FailActiveBatch(TEXT("issue_failed"), FString::Printf(TEXT("（走神了：%s）"), *IssueError));
	}
}

void UAIBrainComponent::ConsumeActiveBatch(const TCHAR* Outcome)
{
	UE_LOG(LogTemp, Warning, TEXT("[Agent] consume batch=#%d events=%d [%s] outcome=%s"),
		ActiveBatchId, ActiveBatch.Num(), *JoinActiveBatchIds(), Outcome);

	// 埋点：这一批的每条事件都在这里走完一生（consumed）。必须在 Reset 之前记 ——
	// 事件的 TraceEventEnd 要看队列深度，而队列本身不变。
	for (const FQueuedEvent& Item : ActiveBatch)
	{
		TraceEventEnd(Item, TEXT("consumed"), TEXT(""));
	}

	ActiveBatch.Reset();
	ActiveBatchId = 0;
}

int32 UAIBrainComponent::RequeueActiveBatch(const FString& Reason)
{
	const USmartNPCAgentSettings& Settings = *GetDefault<USmartNPCAgentSettings>();
	const int32 BatchId = ActiveBatchId;
	const int32 BatchSize = ActiveBatch.Num();

	TArray<FQueuedEvent> Survivors;
	Survivors.Reserve(BatchSize);
	int32 DroppedCount = 0;
	int32 MergedCount = 0;

	for (FQueuedEvent& Item : ActiveBatch)
	{
		++Item.Replays;

		// 回队 = 重新排队：上一次成批的时刻作废，下次成批再盖一次 ——
		// 否则「投递耗时」会按上一次的成批时间算，越回队越短。
		Item.FormedAtSeconds = 0.0;

		if (Item.Replays > Settings.MaxEventReplays)
		{
			++DroppedCount;
			UE_LOG(LogTemp, Warning, TEXT("[Agent] drop event=%s reason=replay_limit attempts=%d"),
				*Item.Event.Id, Item.Replays);

			// 埋点：重投用尽（dropped / replay_limit）。它已经被尝试过 Item.Replays 次。
			TraceEventEnd(Item, TEXT("dropped"), TEXT("replay_limit"));
			continue;
		}

		// 回队也要遵守合并键：队列里已经有同键的事件，说明它是这一条之后到达的更新值，
		// 旧的不再放回（否则「旧 entered 在飞、新 left 已入队 → 失败回队」会让同一批里
		// 出现两条同键事件，违反「同键只留最新」）。被替换不算丢失。
		if (!Item.Event.MergeKey.IsEmpty())
		{
			const FQueuedEvent* Newer = EventQueue.FindByPredicate(
				[&Item](const FQueuedEvent& Queued)
				{
					return Queued.Event.MergeKey == Item.Event.MergeKey;
				});
			if (Newer)
			{
				++MergedCount;
				UE_LOG(LogTemp, Warning,
					TEXT("[Agent] merge requeue event=%s replaces=%s key=%s (newer queued event wins)"),
					*Newer->Event.Id, *Item.Event.Id, *Item.Event.MergeKey);

				// 埋点：回队的这条被队列里更新的一条顶掉（merged / requeue）。
				TraceEventEnd(Item, TEXT("merged"), TEXT("requeue"));
				continue;
			}

			// 防御：同一批里理论上不会有两同键（入队时已经合并），但回队链路上仍去重，
			// 保留较新的那条（ActiveBatch 按入队顺序，后面的更新）。
			const int32 ExistingIndex = Survivors.IndexOfByPredicate(
				[&Item](const FQueuedEvent& Candidate)
				{
					return Candidate.Event.MergeKey == Item.Event.MergeKey;
				});
			if (ExistingIndex != INDEX_NONE)
			{
				++MergedCount;
				UE_LOG(LogTemp, Warning,
					TEXT("[Agent] merge requeue event=%s replaces=%s key=%s (newer batch event wins)"),
					*Item.Event.Id, *Survivors[ExistingIndex].Event.Id, *Item.Event.MergeKey);

				// 埋点：同批里较旧的那条被较新的顶掉（merged / requeue）。
				TraceEventEnd(Survivors[ExistingIndex], TEXT("merged"), TEXT("requeue"));
				Survivors[ExistingIndex] = Item;
				continue;
			}
		}

		Survivors.Add(Item);
	}

	// 回队事件按原顺序放回队首：它们比之后到达的事件先发生。
	if (Survivors.Num() > 0)
	{
		Survivors.Append(EventQueue);
		EventQueue = MoveTemp(Survivors);
	}

	// 回队同样受队列上限约束，否则「32 + 一整批」会突破上限。
	EnforceQueueCap();

	UE_LOG(LogTemp, Warning,
		TEXT("[Agent] requeue batch=#%d events=%d merged=%d dropped=%d reason=%s queue=%d"),
		BatchId, BatchSize - DroppedCount - MergedCount, MergedCount, DroppedCount, *Reason, EventQueue.Num());

	ActiveBatch.Reset();
	ActiveBatchId = 0;

	return DroppedCount;
}

void UAIBrainComponent::FailActiveBatch(const FString& Reason, const FString& DropMessage)
{
	// 埋点：失败也是决策链的一种结局 —— 传输错误 / HTTP 错误 / 协议解析失败都是在
	// OnLLMHttpComplete 里直接走进来的，它们各自没有单独写过行，这里是统一的兜底。
	// 已经写过一条的调用点（aborted / digest / issue）由 bChainTraceActive 守卫吸收，
	// 不会变成同一条链的第二行。
	EndDecisionChainTrace(TEXT("error"), Reason);

	// 这一批的 digest 还没配上决策，先弹回来，保持转录自洽。
	PopPendingUserTurn();

	const int32 DroppedCount = RequeueActiveBatch(*Reason);

	ResetToolLoop();

	if (DroppedCount > 0 && !DropMessage.IsEmpty())
	{
		BroadcastOnGameThread(false, DropMessage);
	}

	ScheduleNextBatch();
}

void UAIBrainComponent::ScheduleNextBatch()
{
	if (EventQueue.Num() == 0)
	{
		return;
	}

	// 延后一拍：当前调用栈可能还在 HTTP 回调或行为层广播里。
	TWeakObjectPtr<UAIBrainComponent> WeakThis(this);
	AsyncTask(ENamedThreads::GameThread, [WeakThis]()
	{
		UAIBrainComponent* Self = WeakThis.Get();
		if (!Self || Self->bToolLoopActive)
		{
			return;
		}

		// 门槛用队列里的最高档：这样批次日志的 trigger= 才对得上「是谁把它叫起来的」。
		// （以前固定用 Flush，一条被拖延的抢占事件也会被记成 trigger=Flush。）
		// 只剩「分批」及以下时用不着调度器插手 —— 那是 Persona 节拍的活。
		const ESmartNPCEventDisposition Highest = Self->HighestQueuedDisposition();
		if (Highest < ESmartNPCEventDisposition::Flush)
		{
			return;
		}

		Self->TryStartNextBatch(Highest);
	});
}

ESmartNPCEventDisposition UAIBrainComponent::HighestQueuedDisposition() const
{
	ESmartNPCEventDisposition Highest = ESmartNPCEventDisposition::Piggyback;
	for (const FQueuedEvent& Item : EventQueue)
	{
		if (Item.Event.Disposition > Highest)
		{
			Highest = Item.Event.Disposition;
		}
	}
	return Highest;
}

bool UAIBrainComponent::IssueRequest(FString& OutError, bool bIsRetry)
{
	// 计时起点：每次真正发出请求的时刻（首次与重试都覆盖）。
	GLastLLMRequestStartSeconds = FPlatformTime::Seconds();

	const FString APIKey = GetLLMAPIKey();
	if (APIKey.IsEmpty())
	{
		OutError = TEXT("No LLM API key. Set the SMARTNPC_LLM_API_KEY environment variable, fill Config/LocalSecrets.ini, or call SetLLMAPIKey().");
		return false;
	}

	TSharedPtr<FJsonObject> Root = MakeShared<FJsonObject>();

	// Provider 是唯一权威：选本地就用 LocalBaseUrl / LocalModel，无视上面那两栏（它们常被旧值粘住）。
	const bool bLocal = (Provider == ELLMProvider::LocalQwen);
	const FString EffectiveBaseUrl = bLocal ? LocalBaseUrl : LLM_BaseUrl;
	const FString EffectiveModel = bLocal ? LocalModel : LLM_Model;

	Root->SetStringField(TEXT("model"), EffectiveModel);
	Root->SetBoolField(TEXT("stream"), false);

	UE_LOG(LogTemp, Warning, TEXT("[LLM] request -> %s model=%s (provider=%s)"),
		*EffectiveBaseUrl, *EffectiveModel, bLocal ? TEXT("LocalQwen") : TEXT("DeepSeek"));

	// 注意：不要给 Ollama 的 /v1 端点发 `think` 字段 —— 它会被当成提示词标记塞进消息里
	// （实测 "say hi" 变成 "say hi /think"），反而让模型继续思考、content 留空。
	// 本地模型的思考开销由 MaxOutputTokens 兜住：思考先吃 token，之后才是 content。

	// 本地服务器只保证基础对话，JSON Output 与 thinking 都只在云端发。
	if (bUseJSONResponseFormat && !bLocal)
	{
		TSharedPtr<FJsonObject> ResponseFormat = MakeShared<FJsonObject>();
		ResponseFormat->SetStringField(TEXT("type"), TEXT("json_object"));
		Root->SetObjectField(TEXT("response_format"), ResponseFormat);
	}
	Root->SetNumberField(TEXT("max_tokens"), MaxOutputTokens);

	// 采样温度：A/B 对比用 0（可复现），演示可调到 0.7（台词自然）。
	Root->SetNumberField(TEXT("temperature"), Temperature);

	// NPC 对话不需要思考过程：关掉更快也更省，同时是以后升级到 strict tool calls 的前提。
	// 本地服务器（Ollama）不认识这个字段，由 bSendThinkingField 控制是否发送。
	if (bSendThinkingField && !bLocal)
	{
		TSharedPtr<FJsonObject> Thinking = MakeShared<FJsonObject>();
		Thinking->SetStringField(TEXT("type"), TEXT("disabled"));
		Root->SetObjectField(TEXT("thinking"), Thinking);
	}

	TArray<TSharedPtr<FJsonValue>> MsgArray;
	MsgArray.Reserve(ConversationMessages.Num() + 1);

	// system 只进请求体，不写入 ConversationMessages —— 历史里只留真正的对话。
	{
		TSharedPtr<FJsonObject> SystemMsg = MakeShared<FJsonObject>();
		SystemMsg->SetStringField(TEXT("role"), TEXT("system"));
		SystemMsg->SetStringField(TEXT("content"), ComposeSystemPrompt(bIsRetry));
		MsgArray.Add(MakeShared<FJsonValueObject>(SystemMsg));
	}

	// 验收证据：这一轮真正发出去的 prompt 带上了「刚被打断」（否则模型只能靠猜）。
	// 放在发请求的地方而不是 ComposeSystemPrompt 里：那条路每次决策会被走两遍（裁历史 + 组装）。
	if (BatchHasInterrupt())
	{
		UE_LOG(LogTemp, Log, TEXT("[Agent] system prompt: interrupt notice sent batch=#%d step=%d retry=%s"),
			ActiveBatchId, ToolStepCount, bIsRetry ? TEXT("yes") : TEXT("no"));
	}

	for (const FLLMChatMessage& M : ConversationMessages)
	{
		TSharedPtr<FJsonObject> MsgObj = MakeShared<FJsonObject>();
		MsgObj->SetStringField(TEXT("role"), M.Role);
		MsgObj->SetStringField(TEXT("content"), M.Content);
		MsgArray.Add(MakeShared<FJsonValueObject>(MsgObj));
	}

	// 本次决策链的 [观察] 追加在最后（不写入历史），利于 prompt 前缀缓存命中。
	for (const FLLMChatMessage& M : LoopObservations)
	{
		TSharedPtr<FJsonObject> MsgObj = MakeShared<FJsonObject>();
		MsgObj->SetStringField(TEXT("role"), M.Role);
		MsgObj->SetStringField(TEXT("content"), M.Content);
		MsgArray.Add(MakeShared<FJsonValueObject>(MsgObj));
	}

	Root->SetArrayField(TEXT("messages"), MsgArray);

	FString Body;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Body);
	if (!FJsonSerializer::Serialize(Root.ToSharedRef(), Writer))
	{
		OutError = TEXT("Failed to serialize request JSON.");
		return false;
	}

	FHttpModule& HttpModule = FHttpModule::Get();
	if (!HttpModule.IsHttpEnabled())
	{
		OutError = TEXT("HTTP is disabled in project settings.");
		return false;
	}

	TSharedRef<IHttpRequest> Req = HttpModule.CreateRequest();
	PendingLLMRequest = Req;
	Req->SetVerb(TEXT("POST"));
	Req->SetURL(BuildChatCompletionsUrl(EffectiveBaseUrl));
	Req->SetHeader(TEXT("Content-Type"), TEXT("application/json"));
	Req->SetHeader(TEXT("Authorization"), FString::Printf(TEXT("Bearer %s"), *APIKey));
	Req->SetContentAsString(Body);

	// 调用代号：每次真正发出请求都换一个，并绑进这次回调。
	// 被抢占取消的旧请求若迟到回调，代号对不上，在 OnLLMHttpComplete 里被丢弃。
	const uint64 CallSerial = NextCallSerial++;
	ActiveCallSerial = CallSerial;

	// 弱引用捕获：组件销毁后回调直接落空（异步里不裸拿 this）。
	TWeakObjectPtr<UAIBrainComponent> WeakThis(this);
	Req->OnProcessRequestComplete().BindLambda(
		[WeakThis, CallSerial](FHttpRequestPtr Request, FHttpResponsePtr Response, bool bConnectedSuccessfully)
		{
			if (UAIBrainComponent* Self = WeakThis.Get())
			{
				Self->OnLLMHttpComplete(CallSerial, Request, Response, bConnectedSuccessfully);
			}
		});

	UE_LOG(LogTemp, Warning, TEXT("[LLM] call serial=%llu issued (step=%d retry=%s)"),
		CallSerial, ToolStepCount, bIsRetry ? TEXT("yes") : TEXT("no"));

	if (!Req->ProcessRequest())
	{
		// 启动失败 = 回调永远不会来。必须当场把这条调用收干净，否则 bToolLoopActive 会永远为真
		// （之后所有事件都被「已有链在跑」挡在门外），也不会有人写决策行、没人重试 ——
		// 表现就像这只猫突然死了。清掉句柄与代号，让调用方走正常的失败路径（整批回队）。
		PendingLLMRequest.Reset();
		ActiveCallSerial = 0;
		OutError = TEXT("HTTP request failed to start; no callback will arrive.");
		return false;
	}

	// 埋点：真正发出去的调用才计数（启动失败不该算一次调用）。
	// 链内的调用次数也在这里累加：传输失败 / 被取消的调用没有 usage，但确实发出去过。
	if (bChainTraceActive)
	{
		++ChainCallCount;
	}

	if (USmartNPCTelemetrySubsystem* Telemetry = GetTelemetry())
	{
		Telemetry->NoteCall(GetNameSafe(GetOwner()));
	}

	return true;
}

void UAIBrainComponent::OnLLMHttpComplete(uint64 CallSerial, FHttpRequestPtr Request, FHttpResponsePtr Response, bool bConnectedSuccessfully)
{
	// 迟到回调：这次回调不属于当前调用（被抢占取消、或已被新请求替代）。
	// 必须先查代号再动 PendingLLMRequest —— 否则会把新调用的句柄清掉。
	if (CallSerial != ActiveCallSerial)
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] drop stale llm callback serial=%llu active=%llu (preempted or superseded)"),
			CallSerial, ActiveCallSerial);
		return;
	}

	PendingLLMRequest.Reset();

	// 计时终点：本次请求的纯往返回耗时（不含动作执行）。
	if (GLastLLMRequestStartSeconds > 0.0)
	{
		const double RttMs = (FPlatformTime::Seconds() - GLastLLMRequestStartSeconds) * 1000.0;
		GLastLLMRequestStartSeconds = 0.0;
		GLLMRttSumMs += RttMs;
		++GLLMRttCount;
		UE_LOG(LogTemp, Log, TEXT("[LLM] rtt=%.0fms n=%d avg=%.0fms"),
			RttMs, GLLMRttCount, GLLMRttSumMs / FMath::Max(1, GLLMRttCount));

		// 埋点：面板上的「平均往返」用这一次样本累计（每个回调恰好一次，迟到回调已在上面返回）。
		if (USmartNPCTelemetrySubsystem* Telemetry = GetTelemetry())
		{
			Telemetry->NoteRequestRtt(GetNameSafe(GetOwner()), RttMs);
		}
	}

	if (!bConnectedSuccessfully || !Response.IsValid())
	{
		FailActiveBatch(TEXT("network"), TEXT("Network error or invalid response."));
		return;
	}

	const int32 Code = Response->GetResponseCode();
	const FString Raw = Response->GetContentAsString();

	if (Code < 200 || Code >= 300)
	{
		FString ErrMsg = FString::Printf(TEXT("HTTP %d"), Code);
		TSharedPtr<FJsonObject> JsonParsed;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Raw);
		if (FJsonSerializer::Deserialize(Reader, JsonParsed) && JsonParsed.IsValid())
		{
			const TSharedPtr<FJsonObject>* ErrObj = nullptr;
			if (JsonParsed->TryGetObjectField(TEXT("error"), ErrObj) && ErrObj && (*ErrObj).IsValid())
			{
				FString ApiMsg;
				if ((*ErrObj)->TryGetStringField(TEXT("message"), ApiMsg))
				{
					ErrMsg = ApiMsg;
				}
			}
		}
		else if (Raw.Len() > 0 && Raw.Len() < 512)
		{
			ErrMsg = Raw;
		}

		FailActiveBatch(FString::Printf(TEXT("http_%d"), Code), ErrMsg);
		return;
	}

	TSharedPtr<FJsonObject> JsonParsed;
	const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Raw);
	if (!FJsonSerializer::Deserialize(Reader, JsonParsed) || !JsonParsed.IsValid())
	{
		FailActiveBatch(TEXT("bad_response"), TEXT("Failed to parse response JSON."));
		return;
	}

	// 计费：先把 usage 记账 —— 无论后面的内容解析成不成功，这些 token 都已经花掉了。
	RecordUsage(JsonParsed);

	const TArray<TSharedPtr<FJsonValue>>* Choices = nullptr;
	if (!JsonParsed->TryGetArrayField(TEXT("choices"), Choices) || !Choices || Choices->Num() == 0)	{
		FailActiveBatch(TEXT("no_choices"), TEXT("Response has no choices."));
		return;
	}

	const TSharedPtr<FJsonObject> Choice0 = (*Choices)[0]->AsObject();
	if (!Choice0.IsValid())
	{
		FailActiveBatch(TEXT("bad_choice"), TEXT("choices[0] is invalid."));
		return;
	}

	const TSharedPtr<FJsonObject>* MessagePtr = nullptr;
	if (!Choice0->TryGetObjectField(TEXT("message"), MessagePtr) || !MessagePtr || !(*MessagePtr).IsValid())
	{
		FailActiveBatch(TEXT("no_message"), TEXT("Response has no message."));
		return;
	}

	FString FinishReason;
	Choice0->TryGetStringField(TEXT("finish_reason"), FinishReason);

	FString Content;
	if (!(*MessagePtr)->TryGetStringField(TEXT("content"), Content))
	{
		HandleDecisionFailure(TEXT("missing-content"), Raw, FinishReason);
		return;
	}

	Content.TrimStartAndEndInline();
	if (Content.IsEmpty())
	{
		HandleDecisionFailure(TEXT("empty-content"), FString(), FinishReason);
		return;
	}

	FNPCDecision Decision;
	FString ParseError;
	if (!ParseDecision(Content, Decision, ParseError))
	{
		HandleDecisionFailure(ParseError, Content, FinishReason);
		return;
	}

	++StatOk;
	RetryAttempts = 0;

	// ---- noop：这一批什么都不做 ----
	if (Decision.bNoop)
	{
		const bool bHasPlayerSpeech = BatchHasPlayerSpeech();
		const bool bHasInterrupt = BatchHasInterrupt();
		UE_LOG(LogTemp, Warning, TEXT("[LLM] noop batch=#%d events=%d player_speech=%s interrupt=%s"),
			ActiveBatchId, ActiveBatch.Num(), bHasPlayerSpeech ? TEXT("yes") : TEXT("no"),
			bHasInterrupt ? TEXT("yes") : TEXT("no"));

		if (BatchMustEnterTranscript())
		{
			// 例外：批次里含玩家说话或打断时，即使 noop 也进转录 ——
			// 玩家原话与「为什么上一轮不见了」都不能丢。
			RecordDecisionInTranscript(Content, TEXT("noop"));
		}
		else
		{
			PopPendingUserTurn();
		}

		// 埋点：noop 也是一条完整的决策（output 留空 —— 它本来就没说话）。
		EndDecisionChainTrace(TEXT("noop"), FString());
		ConsumeActiveBatch(TEXT("noop"));
		ResetToolLoop();
		ScheduleNextBatch();
		return;
	}

	// ---- final_answer：本次决策链结束 ----
	if (Decision.bFinalAnswer)
	{
		UE_LOG(LogTemp, Warning, TEXT("[LLM] final_answer steps=%d speech=\"%s\" (finish=%s) ok=%d retry=%d fail=%d"),
			ToolStepCount, *Decision.Speech, *FinishReason, StatOk, StatRetry, StatFail);

		// 埋点：链的正常结局 —— output 就是那句台词（CSV 里截到 80 字符）。
		EndDecisionChainTrace(TEXT("final_answer"), Decision.Speech);
		RecordDecisionInTranscript(Content, TEXT("final_answer"));
		ConsumeActiveBatch(TEXT("final_answer"));
		ResetToolLoop();

		BroadcastOnGameThread(true, Decision.Speech);
		ScheduleNextBatch();
		return;
	}

	// ---- tool_call：占一步，交给行为层执行 ----
	++ToolStepCount;

	UE_LOG(LogTemp, Warning, TEXT("[LLM] tool_call step=%d tool=%s target=\"%s\""),
		ToolStepCount, *Decision.ToolId, *Decision.Target);

	if (ToolStepCount > MaxToolSteps)
	{
		AbortToolLoop(TEXT("step_limit"));
		return;
	}

	// 原地打转检测：同一工具 + 同一参数连续两次 -> 直接中止。
	const FString Signature = FString::Printf(TEXT("%s|%s"), *Decision.ToolId, *Decision.Target);
	if (!LastToolSignature.IsEmpty() && Signature == LastToolSignature)
	{
		AbortToolLoop(TEXT("repeated_call"));
		return;
	}
	LastToolSignature = Signature;

	PushRecentAction(Decision.Target.IsEmpty()
		? Decision.ToolId
		: FString::Printf(TEXT("%s(%s)"), *Decision.ToolId, *Decision.Target));

	// 决策链中间步骤的工具调用 JSON 不写进历史：保持「一批事件 = 一对 user/assistant」。
	ToolStartedAt = FPlatformTime::Seconds();
	bAwaitingToolResult = true;

	// 决策代号 + 步数：行为层回填结果时原样带回，组件据此丢弃迟到的上报。
	Decision.DecisionSerial = ActiveBatchId;
	Decision.Step = ToolStepCount;

	OnNPCDecision.Broadcast(Decision);
}

void UAIBrainComponent::HandleDecisionFailure(const FString& Reason, const FString& RawContent, const FString& FinishReason)
{
	FString FinalReason = Reason;
	const FString RawSnippet = RawContent.Len() > 200 ? RawContent.Left(200) : RawContent;

	// 先重试：JSON Output 偶发返回空内容是服务端的已知问题，重发一次通常就好。
	if (RetryAttempts < MaxRetries)
	{
		++RetryAttempts;
		++StatRetry;

		UE_LOG(LogTemp, Warning, TEXT("[LLM] decision retry reason=%s (finish=%s) %d/%d"),
			*FinalReason, *FinishReason, RetryAttempts, MaxRetries);

		FString IssueError;
		if (IssueRequest(IssueError, /*bIsRetry=*/true))
		{
			return;     // 重发成功，结果走下一次回调
		}

		FinalReason = FString::Printf(TEXT("%s; resend failed: %s"), *FinalReason, *IssueError);
	}

	// 重试用尽：整批回队等重投（FailActiveBatch 负责弹回 digest、计数与超限丢弃）。
	++StatFail;

	UE_LOG(LogTemp, Error, TEXT("[LLM] decision FAIL  reason=%s (finish=%s) raw=\"%s\" ok=%d retry=%d fail=%d"),
		*FinalReason, *FinishReason, *RawSnippet, StatOk, StatRetry, StatFail);

	// 埋点：这条链的结局是 error，output 就是最后那句原因（重试的失败不算，链还在继续）。
	EndDecisionChainTrace(TEXT("error"), FinalReason);

	FailActiveBatch(FinalReason, FString::Printf(TEXT("（走神了：%s）"), *FinalReason));
}

void UAIBrainComponent::GetDebugSnapshot(FSmartNPCAgentDebugSnapshot& Out) const
{
	Out = FSmartNPCAgentDebugSnapshot();

	// 面板显示的是「哪只猫」：用 Actor 名（日志与 CSV 里的也是它），不是 NPC_Name 属性。
	Out.NpcName = GetNameSafe(GetOwner());
	Out.CurrentState = CurrentStateHint;
	Out.PersistentIntent = PersistentIntentHint;

	// uint64 不能当蓝图属性（这就是这一栏是 FString 的原因）。
	Out.CallSerialText = ActiveCallSerial > 0
		? FString::Printf(TEXT("%llu"), ActiveCallSerial)
		: FString(TEXT("-"));

	Out.bAutonomous = IsAgentAutonomousEnabled();
	Out.bChainActive = bToolLoopActive;
	Out.bAwaitingTool = bAwaitingToolResult;
	Out.ActiveBatchId = ActiveBatchId;
	Out.ActiveBatchEvents = ActiveBatch.Num();
	Out.ToolSteps = ToolStepCount;
	Out.QueueCount = EventQueue.Num();
	Out.QueueLimit = GetDefault<USmartNPCAgentSettings>()->MaxQueuedEvents;

	// 队列按原顺序给面板：最早的在前，面板从上往下就是「即将被处理」的顺序。
	const double Now = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
	Out.Queue.Reserve(EventQueue.Num());

	for (const FQueuedEvent& Item : EventQueue)
	{
		FSmartNPCEventDebugLine Line;
		Line.Id = Item.Event.Id;
		Line.Type = LexToString(Item.Event.Type);
		Line.Disposition = LexToString(Item.Event.Disposition);
		Line.Replays = Item.Replays;
		Line.WaitSeconds = static_cast<float>(FMath::Max(0.0, Now - Item.Event.EnqueuedAtSeconds));

		// 载荷摘要：压成一行再截断（与 CSV 的 payload 列同一份实现，面板一行放不下换行）。
		bool bPayloadTruncated = false;
		Line.PayloadSummary = CollapseTraceText(Item.Event.Payload, GTraceSummaryChars, bPayloadTruncated);

		Out.Queue.Add(Line);
	}
}
