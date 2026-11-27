// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "SmartNPCAgentSettings.generated.h"

/**
 * 事件驱动 agent 的调度参数（项目设置 → Game → SmartNPC Agent）。
 *
 * 队列上限、每批上限、TTL、重投上限、Persona 节拍集中在这里，不散落在各处；
 * 后面的票把抢占规则等参数继续加进同一张表。
 */
UCLASS(config = Game, defaultconfig, meta = (DisplayName = "SmartNPC Agent"))
class SMARTNPC_API USmartNPCAgentSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	USmartNPCAgentSettings();

	/** 每只 NPC 的事件队列上限。满了按档位从低到高丢弃最旧的一条。 */
	UPROPERTY(config, EditAnywhere, Category = "Queue", meta = (ClampMin = "1"))
	int32 MaxQueuedEvents = 32;

	/** 一次成批最多带走多少条事件；剩下的等这条决策链结束再开下一批。 */
	UPROPERTY(config, EditAnywhere, Category = "Queue", meta = (ClampMin = "1"))
	int32 MaxEventsPerBatch = 8;

	/** 事件在队列里最多等多少秒；成批时超过的直接丢弃（0 = 不过期）。 */
	UPROPERTY(config, EditAnywhere, Category = "Queue", meta = (ClampMin = "0"))
	float EventTtlSeconds = 30.f;

	/** 一整批失败后，每条事件最多回队重投几次（0 = 不重投）。 */
	UPROPERTY(config, EditAnywhere, Category = "Queue", meta = (ClampMin = "0"))
	int32 MaxEventReplays = 2;

	/** 每只 NPC 的 Persona 节拍周期（秒）：每到点检查一次队列，把「分批」事件成批。
	 *  节拍本身不是模型调用 —— 队列里没有到期事件时什么都不发生（空闲零调用）。 */
	UPROPERTY(config, EditAnywhere, Category = "Schedule", meta = (ClampMin = "0.1"))
	float PersonaTickSeconds = 2.f;
};
