// Fill out your copyright notice in the Description page of Project Settings.


#include "SteampuckCatAIController.h"
#include "Perception/AISenseConfig_Sight.h"
#include "Perception/AISenseConfig_Prediction.h"
#include "Perception/AIPerceptionComponent.h"
#include "BehaviorTree/BlackboardComponent.h"
#include "BehaviorTree/BlackboardData.h"
#include "BehaviorTree/BehaviorTreeComponent.h"
#include "BehaviorTree/Blackboard/BlackboardKeyType_Enum.h"
#include "GameFramework/Character.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PawnMovementComponent.h"
#include "Kismet/GameplayStatics.h"
#include "NavigationSystem.h"
#include "NavigationPath.h"
#include "Navigation/PathFollowingComponent.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Serialization/JsonWriter.h"
#include "Serialization/JsonSerializer.h"
#include "HealthComponent.h"
#include "NPCActionRegistry.h"
#include "SmartNPCEventBus.h"
#include "SmartNPCSelfAttributeWatchComponent.h"

namespace
{
	/** 保留一位小数，避免把 7.999999 这种数字塞给模型。 */
	double RoundToTenth(double Value)
	{
		return FMath::RoundToDouble(Value * 10.0) / 10.0;
	}
}

ASteampuckCatAIController::ASteampuckCatAIController()
{
	// 需要 Tick：黑板要等 RunBehaviorTree 之后才存在，所以要在这里补写一次初始状态；
	// 另外每帧同步一次「黑板里的行为状态 → 大脑」，因为 BT 的 Set Behaviour 任务会绕过控制器直写黑板。
	// move_to 没有兜底超时：走多久都不占住大脑，完成 / 失败由行为树自己上报。
	PrimaryActorTick.bCanEverTick = true;

	// 创建感知组件
	AIPerceptionComp = CreateDefaultSubobject<UAIPerceptionComponent>(TEXT("AIPerceptionComp"));
	SetPerceptionComponent(*AIPerceptionComp);

	// 创建并配置视觉感知
	SightConfig = CreateDefaultSubobject<UAISenseConfig_Sight>(TEXT("SightConfig"));
	SightConfig->SightRadius = 1500.f;                  // 进入此距离算"看到"
	SightConfig->LoseSightRadius = 2000.f;              // 超出此距离才算"丢失"
	SightConfig->PeripheralVisionAngleDegrees = 90.f;   // 视野半角(左右各90°)
	SightConfig->SetMaxAge(5.f);
	// 关键:三种阵营都感知,否则看不到没设阵营的玩家
	SightConfig->DetectionByAffiliation.bDetectEnemies    = true;
	SightConfig->DetectionByAffiliation.bDetectNeutrals   = true;
	SightConfig->DetectionByAffiliation.bDetectFriendlies = true;
	
	// 创建并配置预测(Prediction)感知
	PredictionConfig = CreateDefaultSubobject<UAISenseConfig_Prediction>(TEXT("PredictionConfig"));

	// 自身属性变化监听：挂在控制器上（不是 Pawn 上 —— 玩家自己也可能骑同一套猫蓝图，
	// 监听器只该跟着「有 AI 控制器的 NPC」走）。区域 Actor 按 Region 标签动态发现。
	SelfAttributeWatch = CreateDefaultSubobject<USmartNPCSelfAttributeWatchComponent>(TEXT("SelfAttributeWatch"));

	AIPerceptionComp->ConfigureSense(*SightConfig);
	AIPerceptionComp->ConfigureSense(*PredictionConfig);
	AIPerceptionComp->SetDominantSense(SightConfig->GetSenseImplementation());

	// 注意：这里不能写黑板。BlackboardComponent 要等 RunBehaviorTree() 在 BP 的 BeginPlay
	// 里调用后才存在，构造函数阶段 GetBlackboardComponent() 一定是 nullptr。
}

void ASteampuckCatAIController::BeginPlay()
{
	Super::BeginPlay();

	// 绑定感知更新事件到回调
	if (AIPerceptionComp)
	{
		AIPerceptionComp->OnTargetPerceptionUpdated.AddDynamic(
			this, &ASteampuckCatAIController::onTargetPerceptionUpdated);
	}
}

void ASteampuckCatAIController::OnPossess(APawn* InPawn)
{
	Super::OnPossess(InPawn);

	bInitialStateApplied = false;
	bHasPendingMove = false;
	PendingMove = FPendingMove();
	LastMoveResultCode.Reset();
	LastObservedBehaviourName.Reset();
	ActiveToolDecisionSerial = 0;
	ActiveToolStep = 0;
	FaceTarget.Reset();
	FaceElapsedSeconds = 0.f;

	// 决策出口挂在 Pawn 的组件上；OnPossess 是"控制器已拿到 Pawn"的最早时机。
	if (UAIBrainComponent* Component = InPawn ? InPawn->FindComponentByClass<UAIBrainComponent>() : nullptr)
	{
		Component->OnNPCDecision.AddDynamic(this, &ASteampuckCatAIController::HandleLLMDecision);
		// 打断只被允许「停」：大脑负责清队列与杀调用，停下这个动作落到这里。
		Component->OnNPCInterrupted.AddDynamic(this, &ASteampuckCatAIController::HandleBrainInterrupted);
		Brain = Component;
		UE_LOG(LogTemp, Log, TEXT("[LLM] controller bound to %s"), *Component->GetName());
	}
}

void ASteampuckCatAIController::OnUnPossess()
{
	// 松手了就别再对着谁转。
	FaceTarget.Reset();
	FaceElapsedSeconds = 0.f;

	if (Brain.IsValid())
	{
		Brain->OnNPCDecision.RemoveDynamic(this, &ASteampuckCatAIController::HandleLLMDecision);
		Brain->OnNPCInterrupted.RemoveDynamic(this, &ASteampuckCatAIController::HandleBrainInterrupted);
		Brain.Reset();
	}

	Super::OnUnPossess();
}

void ASteampuckCatAIController::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);

	// 转身动画：每帧按固定角速度朝目标转一点（看见玩家时启动）。
	UpdateFacingTurn(DeltaSeconds);

	// 初始状态：Patrol。黑板要等 BP 里的 RunBehaviorTree 才有，所以在这里补一次。
	if (!bInitialStateApplied)
	{
		UBlackboardComponent* BlackboardComp = GetBlackboardComponent();
		if (BlackboardComp)
		{
			WriteBehaviour(*BlackboardComp, TEXT("Default"));
			BlackboardComp->ClearValue(TEXT("ChasingTarget"));
			bInitialStateApplied = true;

			LastObservedBehaviourName = ReadBehaviourName();

			UE_LOG(LogTemp, Warning, TEXT("[LLM] initial state = patrol"));
		}
		return;
	}

	// 黑板里的状态是唯一真相：BT 的 SetNPCBehaviour 任务直写黑板、不会经过 WriteBehaviour，
	// 所以每帧比对一次，变了才推给大脑（system prompt 的「当前状态」不能慢半拍）。
	SyncObservedBehaviour();
}

void ASteampuckCatAIController::OnMoveCompleted(FAIRequestID RequestID, const FPathFollowingResult& Result)
{
	// 引擎对每次移动结束都给出原因码：
	//   Success / Blocked / OffPath / Aborted / Invalid / InvalidPath
	// 其中 Aborted 通常意味着"被行为树掐断"，其余多半是导航本身的问题。
	const UEnum* ResultEnum = StaticEnum<EPathFollowingResult::Type>();
	const FString CodeName = ResultEnum
		? ResultEnum->GetNameStringByValue(static_cast<int64>(Result.Code))
		: TEXT("<unknown>");

	APawn* Cat = GetPawn();
	const double DistanceM = (Cat && bHasPendingMove)
		? FVector::Dist(Cat->GetActorLocation(), PendingMove.GoalLocation) / 100.0
		: -1.0;

	// 待上报移动的导航结果码：失败事件里的 reason 用它（Blocked / OffPath / Aborted ...）。
	if (bHasPendingMove)
	{
		LastMoveResultCode = CodeName;
	}

	// 只在"有移动在等结果"时用 Warning，否则降到 Verbose：
	// GoTo 分支每次移动完成后会重跑，逐帧打 Warning 会把日志刷爆。
	// 注意：UE_LOG 的 verbosity 必须是编译期常量，所以这里分成两段写，不能传变量。
	if (bHasPendingMove)
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] OnMoveCompleted: code=%s | distance_to_goal=%.1fm | pending_move=yes"),
			*CodeName, DistanceM);
	}
	else
	{
		UE_LOG(LogTemp, Verbose, TEXT("[AI] OnMoveCompleted: code=%s | distance_to_goal=%.1fm | pending_move=no"),
			*CodeName, DistanceM);
	}

	Super::OnMoveCompleted(RequestID, Result);
}

void ASteampuckCatAIController::onTargetPerceptionUpdated(AActor* Actor, FAIStimulus Stimulus)
{
	if (!Actor) return;

	UBlackboardComponent* BlackboardComp = GetBlackboardComponent();
	if (!BlackboardComp) return;

	// 只处理带 "Player" 标签的目标
	if (!Actor->ActorHasTag(FName("Player"))) return;

	// 感知只写"事实"：看不看得见 + 最后位置。行为状态由 LLM 决定（NPCBehaviour），
	// 这样感知和 LLM 就不会抢同一把方向盘。
	const bool bSensed = Stimulus.WasSuccessfullySensed();
	const bool bWasInSight = BlackboardComp->GetValueAsBool(TEXT("IsPlayerInSight"));

	BlackboardComp->SetValueAsBool(TEXT("IsPlayerInSight"), bSensed);

	if (!bSensed)
	{
		// 丢失瞬间记下位置，留给"搜索"分支当圆心。
		BlackboardComp->SetValueAsVector(TEXT("LastKnownLocation"), Stimulus.StimulusLocation);
	}

	// 事实没变就不是「变化」：同一「来源 + 是否可见」只在真正翻转时发一条事件。
	// 引擎对视觉刺激的刷新比玩家进出频繁得多，靠这一句避免感知事件刷屏。
	// 反面代价（已接受）：那条事件如果在队列里被丢弃（无 key / 重投用尽，见规格「消费与失败」），
	// 不会因为状态没变而重发 —— 队列本来就是有损的，等下一次翻转即可。
	if (bWasInSight == bSensed)
	{
		UE_LOG(LogTemp, Verbose, TEXT("[AI] perception unchanged (visible=%s); no event"),
			bSensed ? TEXT("true") : TEXT("false"));
		return;
	}

	// 看见的瞬间先转过去：行为树只在追/打的分支里有朝向节点，待命/巡逻时没有。
	// 只转 yaw，不写黑板状态 —— 引擎可以「转」，启动新行为仍然只来自模型。
	if (bSensed)
	{
		StartFacingTurn(Actor);
	}

	// 退化开关（票 08，`SmartNPC.Autonomous 0`）：关掉的是**事件源**，不是感知。
	// 上面的黑板事实（IsPlayerInSight / LastKnownLocation）与转身已经发生，
	// 这里只是不再把「看见 / 丢失」发布成事件 —— 于是没有模型调用，退回一问一答做 A/B。
	// 重新打开**不会补发**当前状态：感知是「变化」事件，猫只对下一次翻转有反应
	// （这是既有语义，不是开关的 bug —— 想立刻看到反应就动一下、让视野翻转一次）。
	if (!IsAgentAutonomousEnabled())
	{
		UE_LOG(LogTemp, Verbose,
			TEXT("[AI] autonomous event sources OFF; perception event suppressed (visible=%s)"),
			bSensed ? TEXT("true") : TEXT("false"));
		return;
	}

	// 发一条「感知变化」事件：来源 = 被感知者，载荷 = 看见/丢失。档位是「分批」，
	// 大脑会等到下一个 Persona 节拍再成批（节拍本身不是模型调用）。
	USmartNPCEventBus* Bus = USmartNPCEventBus::Get(GetWorld());
	if (!Bus)
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] perception event dropped: no event bus in this world"));
		return;
	}

	if (!Bus->PublishPerceptionChanged(Actor, GetPawn(), bSensed, BuildPerceptionPayload(Actor, bSensed, Stimulus)))
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] perception event dropped: %s has no subscribed brain"),
			*GetNameSafe(GetPawn()));
	}
}

void ASteampuckCatAIController::StartFacingTurn(AActor* Target)
{
	APawn* Cat = GetPawn();
	if (!Cat || !Target) return;

	const FRotator Current = Cat->GetActorRotation();
	const float DesiredYaw = (Target->GetActorLocation() - Cat->GetActorLocation()).Rotation().Yaw;

	// 0 = 老行为：瞬间拍过去（留着做 A/B 对比）。
	if (TurnRateDegPerSec <= 0.f)
	{
		Cat->SetActorRotation(FRotator(Current.Pitch, DesiredYaw, Current.Roll));
		FaceTarget.Reset();
		UE_LOG(LogTemp, Warning, TEXT("[AI] turned to face %s (instant, yaw %.1f -> %.1f)"),
			*Target->GetName(), Current.Yaw, DesiredYaw);
		return;
	}

	FaceTarget = Target;
	FaceElapsedSeconds = 0.f;

	UE_LOG(LogTemp, Warning, TEXT("[AI] turn start -> %s (yaw %.1f -> %.1f, %.0f deg/s)"),
		*Target->GetName(), Current.Yaw, DesiredYaw, TurnRateDegPerSec);
}

void ASteampuckCatAIController::UpdateFacingTurn(float DeltaSeconds)
{
	AActor* Target = FaceTarget.Get();
	if (!Target)
	{
		FaceTarget.Reset();
		return;
	}

	APawn* Cat = GetPawn();
	if (!Cat)
	{
		FaceTarget.Reset();
		return;
	}

	// 正在走路、而且运动组件自己管朝向（bOrientRotationToMovement）时把手放开：
	// 两个写入者各转一帧会让猫抖。走路时的朝向本来就该由运动组件负责。
	if (const ACharacter* AsCharacter = Cast<ACharacter>(Cat))
	{
		const UCharacterMovementComponent* MoveComp = AsCharacter->GetCharacterMovement();
		if (MoveComp && MoveComp->bOrientRotationToMovement && MoveComp->Velocity.SizeSquared2D() > FMath::Square(10.f))
		{
			UE_LOG(LogTemp, Log, TEXT("[AI] turn handed to movement (moving %.0f cm/s)"),
				MoveComp->Velocity.Size2D());
			FaceTarget.Reset();
			return;
		}
	}

	FaceElapsedSeconds += DeltaSeconds;

	const FRotator Current = Cat->GetActorRotation();
	const float DesiredYaw = (Target->GetActorLocation() - Cat->GetActorLocation()).Rotation().Yaw;
	const float NewYaw = FMath::FixedTurn(Current.Yaw, DesiredYaw, TurnRateDegPerSec * DeltaSeconds);

	// 只转 yaw，保留原来的 pitch / roll（猫是贴地的角色，俯仰交给动画）。
	Cat->SetActorRotation(FRotator(Current.Pitch, NewYaw, Current.Roll));

	const float RemainingDegrees = FMath::Abs(FRotator::NormalizeAxis(DesiredYaw - NewYaw));
	if (RemainingDegrees <= TurnToleranceDegrees || FaceElapsedSeconds >= TurnDurationSeconds)
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] turn done (remaining=%.1f deg, %.2fs)"),
			RemainingDegrees, FaceElapsedSeconds);
		FaceTarget.Reset();
	}
}

FString ASteampuckCatAIController::BuildPerceptionPayload(AActor* PerceivedActor, bool bVisible, const FAIStimulus& Stimulus)
{
	APawn* Cat = GetPawn();
	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();

	// 用模型已经认识的那套 id：玩家就是 player:0，其余走 actor:N（query_world 同一套）。
	FString TargetId = TEXT("actor:?");
	if (PerceivedActor)
	{
		TargetId = (PerceivedActor == GetPlayerPawn()) ? TEXT("player:0") : RegisterActor(PerceivedActor);
	}

	Payload->SetBoolField(TEXT("visible"), bVisible);
	Payload->SetStringField(TEXT("target"), TargetId);

	if (bVisible)
	{
		if (Cat && PerceivedActor)
		{
			// 距离给整数米：模型的 JSON writer 按 17 位有效数字打印 double，
			// 2.4 会变成 2.4000000000000004 —— 白白浪费 token，也难看。
			Payload->SetNumberField(TEXT("distance_m"),
				FMath::RoundToInt(FVector::Dist(Cat->GetActorLocation(), PerceivedActor->GetActorLocation()) / 100.0));
		}
	}
	else
	{
		// 丢失：给最后位置。坐标比 id 有用 —— 玩家已经不在那儿了，id 也不能当目标走。
		Payload->SetStringField(TEXT("last_location"), Stimulus.StimulusLocation.ToCompactString());
		if (Cat)
		{
			Payload->SetNumberField(TEXT("distance_m"),
				FMath::RoundToInt(FVector::Dist(Cat->GetActorLocation(), Stimulus.StimulusLocation) / 100.0));
		}
	}

	FString Json;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Json);
	if (!FJsonSerializer::Serialize(Payload.ToSharedRef(), Writer))
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] failed to serialize perception payload"));
		return FString();
	}

	return Json;
}

// ---------------------------------------------------------------------------
// 工具分派
// ---------------------------------------------------------------------------

void ASteampuckCatAIController::HandleLLMDecision(FNPCDecision Decision)
{
	// 本次工具调用属于哪条决策链、第几步：SendToolResult 原样带回，供大脑丢弃迟到的上报。
	// 必须在任何提前 return 之前记下 —— 连 unknown_tool 的回填也要对得上代号。
	ActiveToolDecisionSerial = Decision.DecisionSerial;
	ActiveToolStep = Decision.Step;

	const FActionRuntime* Spec = FindActionRuntimeById(Decision.ToolId);
	if (!Spec)
	{
		SendToolResult(Decision.ToolId, false, TEXT("Rejected"), FString(),
			TEXT("unknown_tool"), BuildAvailableToolsHint());
		return;
	}

	UBlackboardComponent* BlackboardComp = GetBlackboardComponent();
	if (!BlackboardComp)
	{
		SendToolResult(Decision.ToolId, false, TEXT("Failed"), FString(),
			TEXT("no_blackboard"), TEXT("行为树还没启动（RunBehaviorTree 没调用），黑板不存在"));
		return;
	}

	// Apply 内部会自己回填结果（成功或失败）；返回 false 表示连执行都没能开始。
	if (!Spec->Apply || !Spec->Apply(*this, *BlackboardComp, Decision))
	{
		SendToolResult(Decision.ToolId, false, TEXT("Failed"), FString(),
			TEXT("apply_failed"), TEXT("工具执行失败，换个方式试试"));
	}
}

// ---------------------------------------------------------------------------
// 各工具执行
// ---------------------------------------------------------------------------

bool ASteampuckCatAIController::ApplyQueryWorldAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
{
	const FString Snapshot = BuildWorldSnapshot();
	if (Snapshot.IsEmpty())
	{
		SendToolResult(TEXT("query_world"), false, TEXT("Failed"), FString(),
			TEXT("apply_failed"), TEXT("采集环境失败"));
		return true;
	}

	SendToolResult(TEXT("query_world"), true, TEXT("Succeeded"), Snapshot, FString(), FString());
	return true;
}

bool ASteampuckCatAIController::ApplyMoveToAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
{
	AActor* Target = nullptr;
	if (!ResolveActorId(Decision.Target, Target) || !Target)
	{
		SendToolResult(TEXT("move_to"), false, TEXT("Rejected"), FString(),
			TEXT("target_not_found"),
			FString::Printf(TEXT("没有 id \"%s\"；先 query_world，从 nearby 里挑"), *Decision.Target));
		return true;
	}

	if (!GetPawn())
	{
		SendToolResult(TEXT("move_to"), false, TEXT("Failed"), FString(),
			TEXT("no_pawn"), TEXT("没有控制任何 Pawn"));
		return true;
	}

	// 先诊断再动手：把"走不过去"拆成四种可分辨的病因，模型和人都能据此处理。
	FVector GoalLocation = FVector::ZeroVector;
	{
		FString RejectCode;
		FString RejectHint;
		if (!ValidateReachability(Target, RejectCode, RejectHint, GoalLocation))
		{
			UE_LOG(LogTemp, Warning, TEXT("[LLM] move_to rejected: %s"), *RejectCode);
			SendToolResult(TEXT("move_to"), false, TEXT("Rejected"), FString(), RejectCode, RejectHint);
			return true;
		}
	}

	// 新的 move_to 顶掉还没上报的旧移动：旧移动是被新指令取代的，不算失败。
	// 不发 ActionCompleted —— 否则旧目标的「到达 / 失败」会变成一条幽灵事件，
	// 在新移动开始后才弹给模型（玩家改道时尤其明显）。
	const bool bSuperseded = bHasPendingMove;
	if (bSuperseded)
	{
		DropPendingMove(TEXT("superseded"));
	}

	// 用「坐标」代替「追 Actor」：实测同一个目标点，MoveToActor 被引擎拒绝，
	// MoveToLocation 却能成功（与接受半径、Stop on Overlap 无关）。
	// 所以 move_to 一律走 TargetLocation，由行为树里的 GoTo 分支执行。
	BlackboardComp.SetValueAsObject(TEXT("ChasingTarget"), nullptr);
	BlackboardComp.SetValueAsVector(TEXT("TargetLocation"), GoalLocation);

	if (!WriteBehaviour(BlackboardComp, TEXT("GoTo")))
	{
		SendToolResult(TEXT("move_to"), false, TEXT("Failed"), FString(),
			TEXT("apply_failed"), TEXT("黑板写不进去（或枚举里还没有 GoTo）"));
		return true;
	}

	FString TargetName = Target->GetActorNameOrLabel();
	if (TargetName.Len() > 32)
	{
		TargetName = TargetName.Left(32);
	}

	PendingMove.TargetId = Decision.Target;
	PendingMove.TargetName = TargetName;
	PendingMove.Target = Target;
	PendingMove.GoalLocation = GoalLocation;
	PendingMove.StartedAt = FPlatformTime::Seconds();
	bHasPendingMove = true;
	LastMoveResultCode.Reset();

	// 目标定下来之后才推意图：WriteBehaviour 时 PendingMove 还是空的。
	PushHintsToBrain();

	// 改道时只改 TargetLocation 不够：行为树里的 Move To 不会因为目标点变化而中止
	//（实测它会继续走到旧目标，然后在旧目标处触发一次「到达」上报 —— 被记到新目标头上）。
	// 显式让行为树中止当前分支、按新黑板重新选分支：旧 Move To 以 Aborted 结束，
	// 不会跑失败上报，新分支会用新的 TargetLocation 重新起步。
	if (bSuperseded)
	{
		if (UBehaviorTreeComponent* BehaviorComp = Cast<UBehaviorTreeComponent>(GetBrainComponent()))
		{
			BehaviorComp->RestartTree(EBTRestartMode::ForceReevaluateRootNode);
			UE_LOG(LogTemp, Warning, TEXT("[LLM] move_to reroute: behavior tree restarted for new target=%s"),
				*Decision.Target);
		}
	}

	UE_LOG(LogTemp, Warning,
		TEXT("[LLM] move_to started: target=%s name=\"%s\" goal=%s decision=#%d step=%d (non-blocking)"),
		*Decision.Target, *TargetName, *GoalLocation.ToCompactString(), Decision.DecisionSerial, Decision.Step);

	// 立即回填 Started：本次决策链马上就能说「这就去」并结束；走路继续，完成 / 失败另发事件。
	// 这就是票 05 的核心 —— 走多久都不再占住大脑。
	TSharedPtr<FJsonObject> Started = MakeShared<FJsonObject>();
	Started->SetStringField(TEXT("target"), Decision.Target);
	Started->SetStringField(TEXT("status"), TEXT("started"));

	FString Json;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Json);
	FJsonSerializer::Serialize(Started.ToSharedRef(), Writer);

	SendToolResult(TEXT("move_to"), true, TEXT("Started"), Json, FString(), FString());
	return true;
}

bool ASteampuckCatAIController::ApplyIdleAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
{
	// 停 = 放弃还没走完的移动；BT 的 GoTo 分支会被黑板状态变化中止，不会再有完成上报。
	DropPendingMove(TEXT("idle_tool"));

	// 停止一切行为，原地站住。枚举里的显示名是 "Default"，但对模型统一叫 "idle"。
	BlackboardComp.ClearValue(TEXT("ChasingTarget"));
	BlackboardComp.ClearValue(TEXT("TargetLocation"));

	if (!WriteBehaviour(BlackboardComp, TEXT("Default")))
	{
		SendToolResult(TEXT("idle"), false, TEXT("Failed"), FString(),
			TEXT("apply_failed"), TEXT("黑板写不进去（或枚举里没有 Default）"));
		return true;
	}

	SendToolResult(TEXT("idle"), true, TEXT("Succeeded"), TEXT("{\"state\":\"idle\"}"), FString(), FString());
	return true;
}

bool ASteampuckCatAIController::ApplyFollowAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
{
	APawn* PlayerPawn = GetPlayerPawn();
	if (!PlayerPawn)
	{
		SendToolResult(TEXT("follow"), false, TEXT("Rejected"), FString(),
			TEXT("no_player"), TEXT("找不到玩家"));
		return true;
	}

	// 跟随/巡逻/战斗都会顶掉还没走完的 move_to：新状态由模型启动，旧移动不再等上报。
	// 必须在写状态之前清掉 —— WriteBehaviour 会把「持久意图」重新推给大脑，
	// 那时 PendingMove 若还在，意图就会错写成「正在前往 X」。
	DropPendingMove(TEXT("follow"));

	BlackboardComp.SetValueAsObject(TEXT("ChasingTarget"), PlayerPawn);
	if (!WriteBehaviour(BlackboardComp, TEXT("Follow")))
	{
		SendToolResult(TEXT("follow"), false, TEXT("Failed"), FString(),
			TEXT("apply_failed"), TEXT("黑板写不进去"));
		return true;
	}

	SendToolResult(TEXT("follow"), true, TEXT("Succeeded"), TEXT("{\"state\":\"follow\"}"), FString(), FString());
	return true;
}

bool ASteampuckCatAIController::ApplyPatrolAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
{
	DropPendingMove(TEXT("patrol"));

	BlackboardComp.ClearValue(TEXT("ChasingTarget"));
	if (!WriteBehaviour(BlackboardComp, TEXT("Patrol")))
	{
		SendToolResult(TEXT("patrol"), false, TEXT("Failed"), FString(),
			TEXT("apply_failed"), TEXT("黑板写不进去"));
		return true;
	}

	SendToolResult(TEXT("patrol"), true, TEXT("Succeeded"), TEXT("{\"state\":\"patrol\"}"), FString(), FString());
	return true;
}

bool ASteampuckCatAIController::ApplyCombatAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
{
	APawn* PlayerPawn = GetPlayerPawn();
	if (!PlayerPawn)
	{
		SendToolResult(TEXT("combat"), false, TEXT("Rejected"), FString(),
			TEXT("no_player"), TEXT("找不到玩家"));
		return true;
	}

	DropPendingMove(TEXT("combat"));

	BlackboardComp.SetValueAsObject(TEXT("ChasingTarget"), PlayerPawn);
	if (!WriteBehaviour(BlackboardComp, TEXT("Combat")))
	{
		SendToolResult(TEXT("combat"), false, TEXT("Failed"), FString(),
			TEXT("apply_failed"), TEXT("黑板写不进去"));
		return true;
	}

	SendToolResult(TEXT("combat"), true, TEXT("Succeeded"), TEXT("{\"state\":\"combat\"}"), FString(), FString());
	return true;
}

// ---------------------------------------------------------------------------
// 行为树上报入口
// ---------------------------------------------------------------------------

void ASteampuckCatAIController::ReportPendingToolResult(bool bSucceeded)
{
	// 没有待上报的移动 = 迟到的重复上报（同一次移动的成功/失败各报一次），
	// 或移动已被新状态顶掉。这里什么都别做 —— 尤其不能把「失败」记到新移动头上。
	if (!bHasPendingMove)
	{
		UE_LOG(LogTemp, Verbose, TEXT("[AI] late move report ignored (no pending move)"));
		return;
	}

	APawn* Cat = GetPawn();
	AActor* Target = PendingMove.Target.Get();
	const bool bTargetGone = (Target == nullptr);
	// 目标在走路途中没了（被销毁 / 流送关掉）：BT 可能仍会走到那个旧坐标并报成功，
	// 但模型要的是「去 Cube」，Cube 没了就是失败 —— 不能拿一个空点谎称到达。
	const bool bArrived = bSucceeded && !bTargetGone;

	const FVector From = Cat ? Cat->GetActorLocation() : FVector::ZeroVector;
	const FVector To = Target ? Target->GetActorLocation() : PendingMove.GoalLocation;
	const int32 DistanceM = Cat ? FMath::RoundToInt(FVector::Dist(From, To) / 100.0) : 0;
	const int32 GoalDistanceM = Cat
		? FMath::RoundToInt(FVector::Dist(From, PendingMove.GoalLocation) / 100.0)
		: 0;

	// 迟到上报：改道时旧 Move To 的中止请求要等下一拍才生效，旧移动理论上可能在这一帧
	// 刚好走完、抢在新移动前面报一次「到达」。猫离当前目标点还有十几米，那一定不是这次
	// 移动的完成 —— 丢弃但保留 pending，等真正属于这次移动的上报（否则会把旧目标当成
	// 新目标到达，模型就会说错「到了」）。
	// 阈值 10 米：BT 的 Move To 接受半径实测约 4 米（final_distance 4.0m），留足余量。
	constexpr int32 MaxArrivalGoalDistanceM = 10;
	if (bSucceeded && !bTargetGone && GoalDistanceM > MaxArrivalGoalDistanceM)
	{
		UE_LOG(LogTemp, Warning,
			TEXT("[AI] drop stale move report: target=%s said=success goal_distance=%dm > %dm (old target?)"),
			*PendingMove.TargetId, GoalDistanceM, MaxArrivalGoalDistanceM);
		return;
	}

	// 这里才真正消费这次上报。
	const FPendingMove Move = PendingMove;
	PendingMove = FPendingMove();
	bHasPendingMove = false;

	// 失败原因：目标消失优先；否则用导航层的结果码（blocked / off_path / invalid ...）。
	FString Reason;
	if (!bArrived)
	{
		if (bTargetGone)
		{
			Reason = TEXT("target_gone");
		}
		else if (!LastMoveResultCode.IsEmpty()
			&& !LastMoveResultCode.Equals(TEXT("Success"), ESearchCase::IgnoreCase))
		{
			Reason = LastMoveResultCode.ToLower();
		}
		else
		{
			Reason = TEXT("unreachable");
		}
	}

	const double ElapsedSeconds = FPlatformTime::Seconds() - Move.StartedAt;
	const FString StateBefore = ReadBehaviourName();

	// 失败后清掉目标（含目标点）：否则行为树会对着同一条走不通的路线反复寻路，
	// 日志刷屏、CPU 白烧，而模型接下来会自己决定要不要换目标。
	if (!bArrived)
	{
		if (UBlackboardComponent* BlackboardComp = GetBlackboardComponent())
		{
			BlackboardComp->ClearValue(TEXT("ChasingTarget"));
			BlackboardComp->ClearValue(TEXT("TargetLocation"));
		}

		// 失败路径兜底：实测行为树不一定自己回 idle（上报那一刻可能还是 goto）。
		// 引擎只被允许「停」——这里补一次强制 idle，保证猫不会对着失败点原地打转。
		if (!ReadBehaviourName().Equals(TEXT("idle"), ESearchCase::IgnoreCase))
		{
			ForceIdle(TEXT("move_failed"));
		}
	}

	// PendingMove 已清：持久意图退回「原地待命 / 按当前状态」，再推给大脑。
	PushHintsToBrain();

	UE_LOG(LogTemp, Warning,
		TEXT("[AI] move report: target=%s status=%s reason=%s state_before=%s state_after=%s elapsed=%.1fs distance=%dm"),
		*Move.TargetId, bArrived ? TEXT("arrived") : TEXT("failed"),
		Reason.IsEmpty() ? TEXT("-") : *Reason,
		*StateBefore, *ReadBehaviourName(), ElapsedSeconds, DistanceM);

	// 到达 / 失败都只发一条事件：下一拍由模型自己说「到了」或解释失败。
	PublishMoveCompleted(Move, bArrived, Reason, DistanceM);
}

void ASteampuckCatAIController::PublishMoveCompleted(const FPendingMove& Move, bool bArrived, const FString& Reason, int32 DistanceM)
{
	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("action"), TEXT("move_to"));
	Payload->SetStringField(TEXT("target"), Move.TargetId);
	if (!Move.TargetName.IsEmpty())
	{
		Payload->SetStringField(TEXT("target_name"), Move.TargetName);
	}
	Payload->SetStringField(TEXT("status"), bArrived ? TEXT("arrived") : TEXT("failed"));
	Payload->SetNumberField(TEXT("distance_m"), DistanceM);
	if (!Reason.IsEmpty())
	{
		Payload->SetStringField(TEXT("reason"), Reason);
	}

	FString Json;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Json);
	if (!FJsonSerializer::Serialize(Payload.ToSharedRef(), Writer))
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] action completed payload failed to serialize; event dropped"));
		return;
	}

	USmartNPCEventBus* Bus = USmartNPCEventBus::Get(GetWorld());
	if (!Bus)
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] action completed event dropped: no event bus in this world"));
		return;
	}

	// Source 与 Addressee 都是自己：这是「我的动作完成了」，不需要别人来转发。
	if (!Bus->PublishActionCompleted(GetPawn(), TEXT("move_to"), Move.TargetId, Json))
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] action completed event dropped: %s has no subscribed brain"),
			*GetNameSafe(GetPawn()));
	}
}

void ASteampuckCatAIController::HandleBrainInterrupted(FString Reason)
{
	// 硬打断：什么都不「启动」，只停。走既有 idle 路径（ForceIdle：清目标 + 写 Default），
	// 与 ActionCompleted 失败路径共用同一条实现 —— 引擎唯一的写行为权限就是这一下。
	// 正在进行的转身也松开：打断之后「面向谁」已经没有意义，下一帧别再写旋转。
	FaceTarget.Reset();
	FaceElapsedSeconds = 0.f;

	const FString ReasonCode = Reason.IsEmpty() ? FString(TEXT("interrupt")) : Reason;
	if (!ForceIdle(ReasonCode))
	{
		// 黑板还没建好（RunBehaviorTree 没调用）：停不下来，但队列与调用已经被大脑清干净了。
		UE_LOG(LogTemp, Warning, TEXT("[AI] interrupt: could not force idle (blackboard not ready, reason=%s)"),
			*ReasonCode);
	}
}

bool ASteampuckCatAIController::ForceIdle(const FString& Reason)
{
	UBlackboardComponent* BlackboardComp = GetBlackboardComponent();
	if (!BlackboardComp)
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] force idle failed: no blackboard (reason=%s)"), *Reason);
		return false;
	}

	// 引擎唯一的写行为权限：停（清目标 + 写 Default）。不产生新的行为状态。
	DropPendingMove(TEXT("force_idle"));
	BlackboardComp->ClearValue(TEXT("ChasingTarget"));
	BlackboardComp->ClearValue(TEXT("TargetLocation"));

	if (!WriteBehaviour(*BlackboardComp, TEXT("Default")))
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] force idle failed: cannot write Default (reason=%s)"), *Reason);
		return false;
	}

	UE_LOG(LogTemp, Warning, TEXT("[AI] force idle: reason=%s"), *Reason);
	return true;
}

bool ASteampuckCatAIController::DropPendingMove(const TCHAR* Reason)
{
	if (!bHasPendingMove)
	{
		return false;
	}

	UE_LOG(LogTemp, Warning, TEXT("[AI] drop pending move: target=%s reason=%s elapsed=%.1fs (no completion event)"),
		*PendingMove.TargetId, Reason, FPlatformTime::Seconds() - PendingMove.StartedAt);

	bHasPendingMove = false;
	PendingMove = FPendingMove();
	LastMoveResultCode.Reset();
	return true;
}

void ASteampuckCatAIController::SyncObservedBehaviour()
{
	const FString Observed = ReadBehaviourName();
	if (Observed.Equals(LastObservedBehaviourName, ESearchCase::IgnoreCase))
	{
		return;
	}

	// 行为树的 SetNPCBehaviour 任务直接写黑板，不经过 WriteBehaviour；在这里补一次同步。
	// 状态迁移本身也是「状态回到 idle」的验收证据，所以用 Warning 记一行（只在真的变化时）。
	UE_LOG(LogTemp, Warning, TEXT("[AI] behaviour %s -> %s"),
		LastObservedBehaviourName.IsEmpty() ? TEXT("<none>") : *LastObservedBehaviourName, *Observed);

	LastObservedBehaviourName = Observed;
	PushHintsToBrain();
}

// ---------------------------------------------------------------------------
// 世界快照 / id 解析
// ---------------------------------------------------------------------------

FString ASteampuckCatAIController::BuildWorldSnapshot()
{
	APawn* Cat = GetPawn();
	if (!Cat)
	{
		return FString();
	}

	TSharedPtr<FJsonObject> Root = MakeShared<FJsonObject>();

	// self
	{
		TSharedPtr<FJsonObject> Self = MakeShared<FJsonObject>();
		Self->SetStringField(TEXT("state"), ReadBehaviourName());

		if (const UHealthComponent* Health = Cat->FindComponentByClass<UHealthComponent>())
		{
			Self->SetNumberField(TEXT("health"), RoundToTenth(Health->CurrentHealth));
			Self->SetNumberField(TEXT("max_health"), RoundToTenth(Health->MaxHealth));
		}

		Root->SetObjectField(TEXT("self"), Self);
	}

	// player
	APawn* PlayerPawn = GetPlayerPawn();
	if (PlayerPawn)
	{
		TSharedPtr<FJsonObject> PlayerObj = MakeShared<FJsonObject>();
		// 距离一律整数米（同感知载荷：double 的 %g 会打出 30.200000000000003）。
		PlayerObj->SetNumberField(TEXT("distance_m"),
			FMath::RoundToInt(FVector::Dist(Cat->GetActorLocation(), PlayerPawn->GetActorLocation()) / 100.0));
		PlayerObj->SetStringField(TEXT("direction"), DirectionWord(Cat, PlayerPawn->GetActorLocation()));

		bool bVisible = false;
		if (const UBlackboardComponent* BlackboardComp = GetBlackboardComponent())
		{
			bVisible = BlackboardComp->GetValueAsBool(TEXT("IsPlayerInSight"));
		}
		PlayerObj->SetBoolField(TEXT("visible"), bVisible);

		Root->SetObjectField(TEXT("player"), PlayerObj);
	}

	// nearby：带 Interactable 标签的 Actor
	struct FNearbyEntry
	{
		AActor* Actor = nullptr;
		double DistanceCm = 0.0;
	};

	TArray<AActor*> Tagged;
	UGameplayStatics::GetAllActorsWithTag(this, InteractableTag, Tagged);

	TArray<FNearbyEntry> Nearby;

	for (AActor* Candidate : Tagged)
	{
		if (!Candidate || Candidate == Cat)
		{
			continue;
		}

		// 活物不算"可交互物"：玩家已经单独作为 player:0 给出了，其他 NPC 也不该混进道具列表。
		if (Candidate->IsA<APawn>())
		{
			continue;
		}

		const double DistanceCm = FVector::Dist(Cat->GetActorLocation(), Candidate->GetActorLocation());
		Nearby.Add({Candidate, DistanceCm});
	}

	Nearby.Sort([](const FNearbyEntry& Left, const FNearbyEntry& Right)
	{
		return Left.DistanceCm < Right.DistanceCm;
	});

	TArray<TSharedPtr<FJsonValue>> NearbyJson;
	const int32 Count = FMath::Min(Nearby.Num(), MaxNearbyActors);
	for (int32 Index = 0; Index < Count; ++Index)
	{
		AActor* Actor = Nearby[Index].Actor;

		FString Name = Actor->GetActorNameOrLabel();
		if (Name.Len() > 12)
		{
			Name = Name.Left(12);
		}

		TSharedPtr<FJsonObject> Item = MakeShared<FJsonObject>();
		Item->SetStringField(TEXT("id"), RegisterActor(Actor));
		Item->SetStringField(TEXT("name"), Name);
		Item->SetStringField(TEXT("category"), TEXT("interactable"));
		Item->SetNumberField(TEXT("distance_m"), FMath::RoundToInt(Nearby[Index].DistanceCm / 100.0));
		Item->SetStringField(TEXT("direction"), DirectionWord(Cat, Actor->GetActorLocation()));

		NearbyJson.Add(MakeShared<FJsonValueObject>(Item));
	}

	Root->SetArrayField(TEXT("nearby"), NearbyJson);
	Root->SetBoolField(TEXT("truncated"), Nearby.Num() > Count);

	FString Json;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Json);
	if (!FJsonSerializer::Serialize(Root.ToSharedRef(), Writer))
	{
		return FString();
	}

	return Json;
}

FString ASteampuckCatAIController::RegisterActor(AActor* Actor)
{
	if (!Actor)
	{
		return FString();
	}

	for (const TPair<int32, TWeakObjectPtr<AActor>>& Pair : KnownActors)
	{
		if (Pair.Value.Get() == Actor)
		{
			return FString::Printf(TEXT("actor:%d"), Pair.Key);
		}
	}

	const int32 NewId = NextActorId++;
	KnownActors.Add(NewId, Actor);

	if (KnownActors.Num() > 32)
	{
		for (auto It = KnownActors.CreateIterator(); It; ++It)
		{
			if (!It->Value.IsValid())
			{
				It.RemoveCurrent();
			}
		}

		while (KnownActors.Num() > 32)
		{
			int32 MinKey = MAX_int32;
			for (const TPair<int32, TWeakObjectPtr<AActor>>& Pair : KnownActors)
			{
				MinKey = FMath::Min(MinKey, Pair.Key);
			}
			KnownActors.Remove(MinKey);
		}
	}

	return FString::Printf(TEXT("actor:%d"), NewId);
}

bool ASteampuckCatAIController::ResolveActorId(const FString& Id, AActor*& OutActor)
{
	const FString Trimmed = Id.TrimStartAndEnd();

	if (Trimmed.Equals(TEXT("player:0"), ESearchCase::IgnoreCase))
	{
		OutActor = GetPlayerPawn();
		return OutActor != nullptr;
	}

	if (Trimmed.StartsWith(TEXT("actor:"), ESearchCase::IgnoreCase))
	{
		const int32 Key = FCString::Atoi(*Trimmed.RightChop(6));
		if (const TWeakObjectPtr<AActor>* Found = KnownActors.Find(Key))
		{
			OutActor = Found->Get();
			return OutActor != nullptr;
		}
	}

	OutActor = nullptr;
	return false;
}

FString ASteampuckCatAIController::DirectionWord(const AActor* From, const FVector& ToLocation)
{
	if (!From)
	{
		return TEXT("unknown");
	}

	const FRotator ToRotation = (ToLocation - From->GetActorLocation()).Rotation();
	const float DeltaYaw = FRotator::NormalizeAxis(ToRotation.Yaw - From->GetActorRotation().Yaw);

	int32 Index = FMath::RoundToInt(DeltaYaw / 45.f);
	Index = ((Index % 8) + 8) % 8;

	static const TCHAR* Words[] =
	{
		TEXT("front"), TEXT("front-right"), TEXT("right"), TEXT("back-right"),
		TEXT("back"), TEXT("back-left"), TEXT("left"), TEXT("front-left")
	};

	return Words[Index];
}

// ---------------------------------------------------------------------------
// 工具
// ---------------------------------------------------------------------------

bool ASteampuckCatAIController::ValidateReachability(AActor* Target, FString& OutCode, FString& OutHint, FVector& OutGoalLocation)
{
	OutGoalLocation = FVector::ZeroVector;

	APawn* Cat = GetPawn();
	UWorld* World = GetWorld();
	UNavigationSystemV1* NavSys = World ? FNavigationSystem::GetCurrent<UNavigationSystemV1>(World) : nullptr;

	if (!NavSys)
	{
		OutCode = TEXT("no_navmesh");
		OutHint = TEXT("场景里没有导航系统：放一个 NavMeshBoundsVolume，等导航重建完再试");
		return false;
	}

	// 1) 自己脚下有没有网格
	FNavLocation SelfLocation;
	if (!Cat || !NavSys->ProjectPointToNavigation(Cat->GetActorLocation(), SelfLocation, FVector(200.f, 200.f, 400.f)))
	{
		OutCode = TEXT("self_off_navmesh");
		OutHint = TEXT("你自己脚下没有导航网格，先扩大 NavMeshBoundsVolume");
		return false;
	}

	// 2) 目标脚下有没有网格
	if (!Target)
	{
		OutCode = TEXT("target_not_found");
		OutHint = TEXT("目标已经不存在了");
		return false;
	}

	FNavLocation TargetLocation;

	// 把目标点朝"自己"的方向推开一段再投影：
	// 目标 Actor 的原点常贴在障碍边缘，直接当终点会让角色卡在边界上、"永远差一点点"。
	const FVector FromTargetToSelf = (SelfLocation.Location - Target->GetActorLocation()).GetSafeNormal();
	const FVector DesiredGoal = Target->GetActorLocation() + FromTargetToSelf * GoalOffsetCm;

	if (!NavSys->ProjectPointToNavigation(DesiredGoal, TargetLocation, FVector(200.f, 200.f, 400.f)))
	{
		// 推开后投不到网格（目标本来就离网格很远）——退回原始位置再试一次。
		if (!NavSys->ProjectPointToNavigation(Target->GetActorLocation(), TargetLocation, FVector(200.f, 200.f, 400.f)))
		{
			OutCode = TEXT("target_off_navmesh");
			OutHint = FString::Printf(TEXT("%s 脚下没有导航网格，先扩大 NavMeshBoundsVolume"),
				*Target->GetActorNameOrLabel());
			return false;
		}
	}

	// 3) 两点之间有没有通路（部分路径也算走不通）
	UNavigationPath* Path = NavSys->FindPathToLocationSynchronously(World, SelfLocation.Location, TargetLocation.Location, Cat);
	if (!Path || !Path->IsValid() || Path->IsPartial())
	{
		OutCode = TEXT("no_path");
		OutHint = TEXT("两点都在网格上，但中间走不通（被挡住，或分属两块不连通的网格）");
		return false;
	}

	UE_LOG(LogTemp, Log, TEXT("[LLM] reachability ok: %s -> %s"),
		*SelfLocation.Location.ToCompactString(), *TargetLocation.Location.ToCompactString());

	OutGoalLocation = TargetLocation.Location;
	return true;
}

FString ASteampuckCatAIController::ReadBehaviourName() const
{
	const UBlackboardComponent* BlackboardComp = GetBlackboardComponent();
	const UBlackboardData* Data = BlackboardComp ? BlackboardComp->GetBlackboardAsset() : nullptr;
	if (!Data)
	{
		return CurrentStateId;
	}

	for (const FBlackboardEntry& Entry : Data->Keys)
	{
		if (Entry.EntryName != TEXT("NPCBehaviour") || !Entry.KeyType)
		{
			continue;
		}

		const UBlackboardKeyType_Enum* EnumKey = Cast<UBlackboardKeyType_Enum>(Entry.KeyType);
		const UEnum* Enum = EnumKey ? EnumKey->EnumType : nullptr;
		if (!Enum)
		{
			break;
		}

		const int32 Value = static_cast<int32>(BlackboardComp->GetValueAsEnum(TEXT("NPCBehaviour")));
		FString Name = Enum->GetDisplayNameTextByValue(Value).ToString().ToLower();

		// 枚举里这个值叫 "Default"，但对模型统一叫 "idle"，免得它把状态和工具名对不上。
		if (Name == TEXT("default"))
		{
			Name = TEXT("idle");
		}

		return Name;
	}

	return CurrentStateId;
}

bool ASteampuckCatAIController::WriteBehaviour(UBlackboardComponent& BlackboardComp, const TCHAR* ValueName){
	uint8 Value = 0;
	if (!ResolveBehaviourValue(&BlackboardComp, ValueName, Value))
	{
		return false;
	}

	BlackboardComp.SetValueAsEnum(TEXT("NPCBehaviour"), Value);
	CurrentStateId = FString(ValueName).ToLower();

	// 自己写的状态也算「已观察」，Tick 里的黑板同步不会把它再记一遍 / 再推一次。
	LastObservedBehaviourName = ReadBehaviourName();

	// 把最新状态与意图同步给 LLM（每次请求的 system prompt 都会带上）。
	PushHintsToBrain();

	return true;
}

void ASteampuckCatAIController::PushHintsToBrain()
{
	if (!Brain.IsValid())
	{
		return;
	}

	Brain->SetCurrentStateHint(ReadBehaviourName());
	Brain->SetPersistentIntentHint(DescribeIntent());
}

FString ASteampuckCatAIController::DescribeIntent() const
{
	// 正在去某处：目标 id + 投影后的目标点，模型据此知道"我正在做什么"。
	// 其余状态交给注册表的状态→意图表（加一个状态不用改这里）。
	if (bHasPendingMove && !PendingMove.TargetId.IsEmpty())
	{
		return FString::Printf(TEXT("正在前往 %s（目标点 %s）"),
			*PendingMove.TargetId, *PendingMove.GoalLocation.ToCompactString());
	}

	return BuildPersistentIntentHint(ReadBehaviourName());
}

APawn* ASteampuckCatAIController::GetPlayerPawn() const
{
	return GetWorld() ? UGameplayStatics::GetPlayerPawn(GetWorld(), 0) : nullptr;
}

void ASteampuckCatAIController::SendToolResult(const FString& ToolId, bool bOk, const FString& Status,
	const FString& ResultJson, const FString& ErrorCode, const FString& ErrorHint)
{
	if (!Brain.IsValid())
	{
		UE_LOG(LogTemp, Warning, TEXT("[LLM] tool result dropped (no brain component)"));
		return;
	}

	FToolResult Result;
	Result.ToolId = ToolId;
	Result.bOk = bOk;
	Result.Status = Status;
	Result.ResultJson = ResultJson;
	Result.ErrorCode = ErrorCode;
	Result.ErrorHint = ErrorHint;
	// 决策代号 + 步数：大脑只接受当前链、当前步的回填；对不上就丢弃并记 stale。
	Result.DecisionSerial = ActiveToolDecisionSerial;
	Result.Step = ActiveToolStep;

	Brain->ReportToolResult(Result);
}

bool ASteampuckCatAIController::ResolveBehaviourValue(UBlackboardComponent* BlackboardComp, const TCHAR* ValueName, uint8& OutValue)
{
	if (!BlackboardComp)
	{
		return false;
	}

	const UBlackboardData* Data = BlackboardComp->GetBlackboardAsset();
	if (!Data)
	{
		UE_LOG(LogTemp, Error, TEXT("[LLM] blackboard component has no BlackboardData asset"));
		return false;
	}

	for (const FBlackboardEntry& Entry : Data->Keys)
	{
		if (Entry.EntryName != TEXT("NPCBehaviour") || !Entry.KeyType)
		{
			continue;
		}

		const UBlackboardKeyType_Enum* EnumKey = Cast<UBlackboardKeyType_Enum>(Entry.KeyType);
		if (!EnumKey)
		{
			UE_LOG(LogTemp, Error, TEXT("[LLM] blackboard key 'NPCBehaviour' is not an enum key"));
			return false;
		}

		UEnum* Enum = EnumKey->EnumType;
		if (!Enum)
		{
			UE_LOG(LogTemp, Error, TEXT("[LLM] blackboard key 'NPCBehaviour' has no enum type assigned"));
			return false;
		}

		// 蓝图枚举（UserDefinedEnum）的内部名通常是 NewEnumerator0 之类的自动名，
		// "Patrol" 只存在于显示名里 —— 所以两者都要比，并且把可用名字打出来方便排查。
		const FString Wanted(ValueName);
		FString Available;

		for (int32 Index = 0; Index < Enum->NumEnums(); ++Index)
		{
			const FString InternalName = Enum->GetNameStringByIndex(Index);
			if (InternalName.EndsWith(TEXT("_MAX")))
			{
				continue;
			}

			const FString DisplayName = Enum->GetDisplayNameTextByIndex(Index).ToString();
			Available += FString::Printf(TEXT("'%s'(%s) "), *DisplayName, *InternalName);

			const bool bMatches = DisplayName.Equals(Wanted, ESearchCase::IgnoreCase)
				|| InternalName.Equals(Wanted, ESearchCase::IgnoreCase)
				|| InternalName.EndsWith(FString(TEXT("::")) + Wanted, ESearchCase::IgnoreCase);

			if (bMatches)
			{
				OutValue = static_cast<uint8>(Enum->GetValueByIndex(Index));
				return true;
			}
		}

		UE_LOG(LogTemp, Error, TEXT("[LLM] enum '%s' has no value '%s'. Available: %s"),
			*Enum->GetName(), ValueName, *Available);
		return false;
	}

	UE_LOG(LogTemp, Error, TEXT("[LLM] blackboard has no key named 'NPCBehaviour'"));
	return false;
}
