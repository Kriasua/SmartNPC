// Fill out your copyright notice in the Description page of Project Settings.

#include "NPCActionRegistry.h"
#include "SteampuckCatAIController.h"
#include "BehaviorTree/BlackboardComponent.h"

const TArray<FActionRuntime>& GetActionRuntimes()
{
	// 加工具：在下面加一行，并在 ASteampuckCatAIController 里实现对应的 Apply。
	static const TArray<FActionRuntime> Table =
	{
		{
			TEXT("query_world"),
			TEXT("查看整个地图：所有可交互物、玩家位置、自己状态。需要知道环境时先调它。"),
			TEXT("无参数"),
			EToolKind::Query,
			[](AAIController& Controller, UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
			{
				ASteampuckCatAIController* Cat = Cast<ASteampuckCatAIController>(&Controller);
				return Cat ? Cat->ApplyQueryWorldAction(BlackboardComp, Decision) : false;
			}
		},
		{
			TEXT("move_to"),
			TEXT("走向一个目标：立即返回 started，不会阻塞本次决策。到达或失败时引擎会发一条 "
				"ActionCompleted 事件另行通知，所以说完「这就去」就可以结束本次决策。target 只能用 query_world 返回的 id。"),
			TEXT("{\"target\": \"目标 id，例如 player:0 或 actor:3\"}"),
			EToolKind::AsyncBT,
			[](AAIController& Controller, UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
			{
				ASteampuckCatAIController* Cat = Cast<ASteampuckCatAIController>(&Controller);
				return Cat ? Cat->ApplyMoveToAction(BlackboardComp, Decision) : false;
			}
		},
		{
			TEXT("idle"),
			TEXT("停下、原地站住，什么都不做。玩家让你停手、别打了、等着时用它。"),
			TEXT("无参数"),
			EToolKind::InstantState,
			[](AAIController& Controller, UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
			{
				ASteampuckCatAIController* Cat = Cast<ASteampuckCatAIController>(&Controller);
				return Cat ? Cat->ApplyIdleAction(BlackboardComp, Decision) : false;
			}
		},
		{
			TEXT("follow"),
			TEXT("进入跟随状态：一直跟着玩家，不需要目标参数。"),
			TEXT("无参数"),
			EToolKind::InstantState,
			[](AAIController& Controller, UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
			{
				ASteampuckCatAIController* Cat = Cast<ASteampuckCatAIController>(&Controller);
				return Cat ? Cat->ApplyFollowAction(BlackboardComp, Decision) : false;
			}
		},
		{
			TEXT("patrol"),
			TEXT("进入巡逻状态：自己在巡逻点之间走动，不需要目标参数。"),
			TEXT("无参数"),
			EToolKind::InstantState,
			[](AAIController& Controller, UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
			{
				ASteampuckCatAIController* Cat = Cast<ASteampuckCatAIController>(&Controller);
				return Cat ? Cat->ApplyPatrolAction(BlackboardComp, Decision) : false;
			}
		},
		{
			TEXT("combat"),
			TEXT("进入战斗状态，追击并开火。玩家说 fight / 打 / 开打 / 干架 / 挑衅你时用它——"
				"不要只是口头回应\"真要打？\"，必须真的切换状态。"),
			TEXT("无参数"),
			EToolKind::InstantState,
			[](AAIController& Controller, UBlackboardComponent& BlackboardComp, const FNPCDecision& Decision)
			{
				ASteampuckCatAIController* Cat = Cast<ASteampuckCatAIController>(&Controller);
				return Cat ? Cat->ApplyCombatAction(BlackboardComp, Decision) : false;
			}
		},
	};

	return Table;
}

const FActionRuntime* FindActionRuntimeById(const FString& Id)
{
	const FString Wanted = Id.TrimStartAndEnd();
	for (const FActionRuntime& Spec : GetActionRuntimes())
	{
		if (Wanted.Equals(Spec.Id, ESearchCase::IgnoreCase))
		{
			return &Spec;
		}
	}
	return nullptr;
}

FString BuildActionPromptLines()
{
	FString Lines;
	for (const FActionRuntime& Spec : GetActionRuntimes())
	{
		Lines += FString::Printf(TEXT("- %s：%s  args：%s\n"), *Spec.Id, *Spec.PromptHint, *Spec.ArgsHint);
	}
	return Lines;
}

FString BuildAvailableToolsHint()
{
	TArray<FString> Ids;
	for (const FActionRuntime& Spec : GetActionRuntimes())
	{
		Ids.Add(Spec.Id);
	}
	return FString::Printf(TEXT("可用工具：%s，也可以直接用 final_answer"), *FString::Join(Ids, TEXT(", ")));
}

FString BuildPersistentIntentHint(const FString& StateName)
{
	// 状态 → 意图。只描述「我正在做什么」，不写黑板、不启动行为。
	// 加一个行为状态：这里加一行（GoTo 的意图带目标 id，由控制器单独拼）。
	struct FStateIntent
	{
		const TCHAR* State;
		const TCHAR* Intent;
	};

	static const FStateIntent Table[] =
	{
		{ TEXT("idle"),   TEXT("原地待命") },
		{ TEXT("patrol"), TEXT("在巡逻点之间巡逻") },
		{ TEXT("follow"), TEXT("跟随玩家") },
		{ TEXT("combat"), TEXT("与玩家交战") },
		{ TEXT("goto"),   TEXT("正在前往目标") },
	};

	const FString Wanted = StateName.TrimStartAndEnd();
	for (const FStateIntent& Row : Table)
	{
		if (Wanted.Equals(Row.State, ESearchCase::IgnoreCase))
		{
			return Row.Intent;
		}
	}

	return TEXT("原地待命");
}
