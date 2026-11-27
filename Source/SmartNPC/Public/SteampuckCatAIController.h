// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "AIController.h"
#include "AIBrainComponent.h"
#include "Perception/AIPerceptionComponent.h"
#include "Perception/AISenseConfig_Prediction.h"
#include "Perception/AISenseConfig_Sight.h"
#include "SteampuckCatAIController.generated.h"

class UBlackboardComponent;
class USmartNPCSelfAttributeWatchComponent;

/**
 * 友方机械猫的 AI 控制器。
 *
 * 职责划分：
 *   - LLM 输出工具调用（query_world / move_to / follow / patrol / combat / final_answer）。
 *   - 控制器负责执行工具、写黑板、把**结构化结果**回填给 UAIBrainComponent（ReAct 循环）。
 *   - 行为树负责"怎么执行"：追谁、走哪条路线、开几枪；move_to 只启动、不占住大脑，
 *     到达 / 失败由 BT 上报，控制器把它转成一条 ActionCompleted 事件。
 *   - 感知只写事实（IsPlayerInSight / LastKnownLocation），不写行为状态。
 *   - 初始状态为 Patrol。
 */
UCLASS()
class SMARTNPC_API ASteampuckCatAIController : public AAIController
{
	GENERATED_BODY()

public:
	ASteampuckCatAIController();

	virtual void OnPossess(APawn* InPawn) override;
	virtual void OnUnPossess() override;
	virtual void Tick(float DeltaSeconds) override;

	/** 每次移动请求结束时引擎都会回调这里，带一个原因码。
	 *  用来区分"导航失败（Blocked / OffPath / Invalid）"与"被行为树掐断（Aborted）"。 */
	virtual void OnMoveCompleted(FAIRequestID RequestID, const FPathFollowingResult& Result) override;

	// ---- 工具执行（由 NPCActionRegistry 的表调用；成功与否都会回填结果）----
	// 参数名刻意避开 "Blackboard"：AAIController 有同名成员，局部同名会触发 C4458（警告即错误）。
	bool ApplyQueryWorldAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision);
	bool ApplyMoveToAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision);
	bool ApplyIdleAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision);
	bool ApplyFollowAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision);
	bool ApplyPatrolAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision);
	bool ApplyCombatAction(UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision);

	/** 行为树的上报入口：BTTask_ReportToolResult 在 Move To 成功/失败后调用。
	 *  名字保留是因为蓝图任务按名字调用；它现在**不再回填工具结果**，而是把「动作完成」
	 *  转成一条 ActionCompleted 事件：到达 / 失败各自触发一次新的推理（猫自己说「到了」或解释失败）。
	 *  没有待上报的移动时是迟到的重复上报，直接忽略。 */
	UFUNCTION(BlueprintCallable, Category = "AI|Agent")
	void ReportPendingToolResult(bool bSucceeded);

	/** 引擎唯一被允许的写行为：停下来（清目标 + 写 Default）。
	 *  不产生新的行为状态、不启动新的动作；ActionCompleted 失败路径与票 07 的硬打断共用。 */
	bool ForceIdle(const FString& Reason);

	/** 大脑收到打断（控制台 `AIStop`）后的通知：立刻停下 —— 走既有 idle 路径
	 *  （ForceIdle：清目标 + 写 Default），并把「当前状态 / 持久意图」推回大脑。
	 *  这是引擎唯一的写行为权限：它可以停，但启动新行为永远只来自模型的下一条决策。 */
	UFUNCTION()
	void HandleBrainInterrupted(FString Reason);

protected:
	virtual void BeginPlay() override;

	// 感知组件本体
	UPROPERTY(VisibleAnywhere, Category = "AI|Perception")
	UAIPerceptionComponent* AIPerceptionComp;

	// 视觉感知配置
	UPROPERTY(VisibleAnywhere, Category = "AI|Perception")
	UAISenseConfig_Sight* SightConfig;

	// 预感感知配置
	UPROPERTY(VisibleAnywhere, Category = "AI|Perception")
	UAISenseConfig_Prediction* PredictionConfig;

	/** 自身属性变化监听（票 06：区域进出）。监听表在 SmartNPCSelfAttributeWatch.h，
	 *  区域 Actor 的标签 / 轮询周期在组件 Details 里可调。 */
	UPROPERTY(VisibleAnywhere, Category = "AI|Agent")
	USmartNPCSelfAttributeWatchComponent* SelfAttributeWatch;

	/** query_world 最多返回几个附近物体。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent", meta = (ClampMin = "1", ClampMax = "10"))
	int32 MaxNearbyActors = 5;

	/** move_to 的目标点会朝"自己"的方向推开这么远（厘米），再投影到网格。
	 *  否则目标点紧贴障碍边缘，角色的胶囊半径会让它永远差一点、判定失败。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent", meta = (ClampMin = "0", ClampMax = "500"))
	float GoalOffsetCm = 120.f;

	/** 可交互物必须带的标签。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent")
	FName InteractableTag = TEXT("Interactable");

	/** 看见玩家时的转身角速度（度/秒）。0 = 瞬间到位（老行为，方便 A/B 对比）。
	 *  默认 360°/s：转 90° 约 0.25 秒，看得见过程但不拖沓。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent", meta = (ClampMin = "0", ClampMax = "1440"))
	float TurnRateDegPerSec = 360.f;

	/** 一次转身最多持续几秒；超时就直接到位（别为了最后一两度磨半天）。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent", meta = (ClampMin = "0.05", ClampMax = "5"))
	float TurnDurationSeconds = 1.2f;

	/** 转到这个角度以内就算到位（度）。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent", meta = (ClampMin = "0.1", ClampMax = "30"))
	float TurnToleranceDegrees = 2.f;

	UFUNCTION()
	void onTargetPerceptionUpdated(AActor* UpdatedActor, FAIStimulus Stimulus);

	/** 开始一次「转身面向」：只转 yaw，按 TurnRateDegPerSec 平滑转过去（不让它瞬间拍过去）。
	 *  行为树只在追/打分支里有朝向节点，待命与巡逻时没有；这是展示层的朝向，
	 *  不写 NPCBehaviour —— 引擎可以「转」，启动新行为仍然只来自模型。 */
	void StartFacingTurn(AActor* Target);

	/** 每帧推进转身动画；到位、超时、目标消失或「正在走路且运动组件自己管朝向」时收手。 */
	void UpdateFacingTurn(float DeltaSeconds);

	/** 感知事件的载荷（结构化 JSON）：看见 = {visible,target,distance_m}；
	 *  丢失 = {visible:false,target,last_location,distance_m}。target 用模型认识的那套 id（player:0 / actor:N）。
	 *  不含方位：看见的瞬间就转向了，写进 digest 会过期两秒。 */
	FString BuildPerceptionPayload(AActor* PerceivedActor, bool bVisible, const FAIStimulus& Stimulus);

	/** 接收 LLM 的工具调用（绑定在 Pawn 的 UAIBrainComponent 上）。 */
	UFUNCTION()
	void HandleLLMDecision(FNPCDecision Decision);

	/** 从黑板键的枚举定义里按名字取数值，避免把序号硬编码进代码。 */
	static bool ResolveBehaviourValue(UBlackboardComponent* BlackboardComp, const TCHAR* ValueName, uint8& OutValue);

private:
	/** 一个正在等 BT 上报的 move_to。 */
	struct FPendingMove
	{
		FString TargetId;

		/** 显示名（actor 标签），写进 ActionCompleted 载荷，让模型知道「到了哪里」。 */
		FString TargetName;

		TWeakObjectPtr<AActor> Target;

		/** 投影到导航网格后的目标点（行为树按它执行 Move To Location）。 */
		FVector GoalLocation = FVector::ZeroVector;

		double StartedAt = 0.0;
	};

	/** 把 NPCBehaviour 写成指定名字对应的枚举值。 */
	bool WriteBehaviour(UBlackboardComponent& BlackboardComp, const TCHAR* ValueName);

	/** 放弃当前移动（不写黑板，只清控制器侧的"等上报"状态）：
	 *  新的 move_to / idle / follow 等会顶掉旧移动，旧移动的 BT 分支随之被中止。 */
	bool DropPendingMove(const TCHAR* Reason);

	/** 动作完成后发一条 ActionCompleted 事件（到达 / 失败共用）。
	 *  载荷是结构化 JSON，合并键按「动作 + 目标 id」；总线不在时只记日志。 */
	void PublishMoveCompleted(const FPendingMove& Move, bool bArrived, const FString& Reason, int32 DistanceM);

	/** 黑板是唯一真相：行为树的 BTTask_SetNPCBehaviour 会直接写黑板、绕过控制器。
	 *  每帧比对一次，状态真的变了才把「当前状态 / 持久意图」推给大脑，并记一行状态迁移。 */
	void SyncObservedBehaviour();

	/** 从黑板上读出当前状态名（小写显示名）。
	 *  必须读黑板而不是读缓存：行为树的 BTTask_SetNPCBehaviour 会直接改黑板、绕过控制器缓存。 */
	FString ReadBehaviourName() const;

	/** 把「当前状态 + 持久意图」推给大脑（每次请求的 system prompt 都会带上）。 */
	void PushHintsToBrain();

	/** 由当前状态与目标推导一句持久意图，例如「正在前往 actor:3」。
	 *  只读，不改黑板：引擎可以停，但启动新行为仍然只来自模型。 */
	FString DescribeIntent() const;

	APawn* GetPlayerPawn() const;

	/** 采集 query_world 的载荷（一段 JSON 文本）。扫全图，不设半径。 */
	FString BuildWorldSnapshot();

	/** Actor <-> 稳定 id（actor:1, actor:2 ...），同一会话内不变。 */
	FString RegisterActor(AActor* Actor);
	bool ResolveActorId(const FString& Id, AActor*& OutActor);

	/** 组 FToolResult 并回填给组件（继续本次决策链）。 */
	void SendToolResult(const FString& ToolId, bool bOk, const FString& Status,
		const FString& ResultJson, const FString& ErrorCode, const FString& ErrorHint);

	/** 走路前的可诊断检查：导航系统 / 自己是否在网格上 / 目标是否在网格上 / 有没有通路。
	 *  失败时给出精确的 code 与 hint（no_navmesh / self_off_navmesh / target_off_navmesh / no_path）。
	 *  成功时 OutGoalLocation 带回投影到网格后的目标点，供按位置移动的回退使用。 */
	bool ValidateReachability(AActor* Target, FString& OutCode, FString& OutHint, FVector& OutGoalLocation);

	/** 8 向方位词（相对 From 的朝向）。 */
	static FString DirectionWord(const AActor* From, const FVector& ToLocation);

	/** 正在转身面向谁（弱引用）。空 = 没有转身在进行。 */
	TWeakObjectPtr<AActor> FaceTarget;

	/** 本次转身已经进行了几秒（超过 TurnDurationSeconds 直接到位）。 */
	float FaceElapsedSeconds = 0.f;

	TWeakObjectPtr<UAIBrainComponent> Brain;

	/** 初始状态（Patrol）只在黑板创建之后写一次。 */
	bool bInitialStateApplied = false;

	/** 当前行为状态 id（patrol / follow / combat），用于 query_world 回传。 */
	FString CurrentStateId = TEXT("patrol");

	/** 最近一次观察到的行为状态（黑板直写也算）。变化时推送给大脑并记一行。 */
	FString LastObservedBehaviourName;

	FPendingMove PendingMove;
	bool bHasPendingMove = false;

	/** 待上报移动最近一次 OnMoveCompleted 的结果码（失败事件里的 reason 用它）。 */
	FString LastMoveResultCode;

	/** 当前决策的代号与步数：SendToolResult 原样带回给大脑，供迟到上报校验。 */
	int32 ActiveToolDecisionSerial = 0;
	int32 ActiveToolStep = 0;

	TMap<int32, TWeakObjectPtr<AActor>> KnownActors;
	int32 NextActorId = 1;
};
