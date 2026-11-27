// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "SmartNPCSelfAttributeWatchComponent.generated.h"

class AAIController;
struct FSelfAttributeWatchRow;

/**
 * 自身属性变化的监听器（票 06 首批只接区域）。
 *
 * 监听表在 `SmartNPCSelfAttributeWatch.h`：属性、条件、档位、载荷各占一栏。
 * 本组件只负责「条件」这一半：每 `PollIntervalSeconds` 秒看一次自己有没有跨过条件，
 * 跨过就发一条 `SelfAttributeChanged` 事件；**不写黑板、不改行为状态** —— 引擎可以停，
 * 但启动新行为永远只来自模型（ADR-0002）。
 *
 * 区域条件（InOutHysteresis）：NPC 的位置进入区域体实际包围盒 = 进入；离开时要求超出
 * 水平扩大 `ExitHysteresisCm` 的包围盒 = 离开。进 / 出两个阈值不同，站在边界上抖动
 * 不会连续触发。
 *
 * 为什么轮询包围盒、不用 overlap 事件：区域体只是「量尺寸」的，不依赖碰撞回调，
 * 关卡设计师不用管碰撞预设；区域 Actor 按标签动态发现，加第二个区域不用改代码。
 * 代价是每 `PollIntervalSeconds` 秒、每只 AI 控制器都要扫一遍全图 Actor
 * （`GetAllActorsWithTag` 没有区域索引）；默认 0.25 秒是「及时」与「开销」的折中，
 * Actor 很多时可以调大。另一条已知取舍：短于轮询间隔的穿越会被整个漏掉 ——
 * 这是轮询相对 overlap 回调的固有代价，区域不是一个「经过就必须记录」的触发器。
 */
UCLASS(ClassGroup = (Custom), meta = (BlueprintSpawnableComponent))
class SMARTNPC_API USmartNPCSelfAttributeWatchComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	USmartNPCSelfAttributeWatchComponent();

	virtual void BeginPlay() override;
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

protected:
	/** 区域 Actor 必须带的标签。默认 `Region`（与 GLOSSARY 的「区域」一致）。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent")
	FName RegionTag = TEXT("Region");

	/** 多久检查一次（秒）。0.25 秒够快，又不至于每帧扫全图标签。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent", meta = (ClampMin = "0.05", ClampMax = "2.0"))
	float PollIntervalSeconds = 0.25f;

private:
	/** 一个被监听的区域当前的进出状态。Actor 用弱引用：不替世界续命。 */
	struct FRegionState
	{
		TWeakObjectPtr<AActor> Region;
		bool bInside = false;
	};

	/** 上次检查时这只控制器控制的 Pawn；换 Pawn（重新 Possess）时清空状态重新判断。 */
	TWeakObjectPtr<APawn> LastPawn;

	TArray<FRegionState> RegionStates;

	float PollAccumulator = 0.f;

	/** 扫一遍关卡里的区域，和上一拍的状态比对，跨过阈值就发事件。 */
	void PollRegions();

	/** 所属控制器；组件只挂在 AI 控制器上（不是 Pawn，避免玩家自己的猫也带上监听器）。 */
	AAIController* GetOwnerController() const;

	/** 发一条「区域变化」事件（进入 / 离开共用）。总线不在时只记日志。 */
	void PublishRegionChanged(AActor* Region, const FSelfAttributeWatchRow& Row, bool bEntered);

	/** 区域事件的结构化载荷：{"attribute":"<Row.Attribute>","name":"<label>","change":"entered|left"}。
	 *  属性名从监听行取，不在这里另写一份。 */
	static FString BuildRegionPayload(const FString& Attribute, AActor* Region, bool bEntered);
};
