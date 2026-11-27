// Fill out your copyright notice in the Description page of Project Settings.

#include "SmartNPCAgentDebugWidget.h"
#include "AIBrainComponent.h"
#include "SmartNPCTelemetry.h"
#include "Components/TextBlock.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Pawn.h"

void USmartNPCAgentDebugWidget::NativeConstruct()
{
	Super::NativeConstruct();

	// 五个文本块全都可选：半成品 WBP 不该崩。但一个都没绑时要说清楚期望的名字，
	// 否则「面板一片空白」会被误判成 C++ 没生效。
	if (!TitleText && !QueueText && !CallStatusText && !LastDecisionText && !StatsText)
	{
		UE_LOG(LogTemp, Warning,
			TEXT("[Agent] panel: this WBP binds none of TitleText / QueueText / CallStatusText / ")
			TEXT("LastDecisionText / StatsText — add TextBlocks with exactly those names"));
	}

	if (!TargetBrain.IsValid())
	{
		PickBrain();
	}

	// 先画一次，别让标题空到第一个刷新周期。
	RefreshAccumulator = 0.f;
	RefreshPanel();
}

void USmartNPCAgentDebugWidget::NativeTick(const FGeometry& MyGeometry, float InDeltaTime)
{
	Super::NativeTick(MyGeometry, InDeltaTime);

	// 节流：面板是给人看的，默认 0.25 秒一次足够；空闲时只有一次比较，没有模型调用。
	const float Interval = FMath::Max(0.05f, RefreshIntervalSeconds);
	RefreshAccumulator += InDeltaTime;
	if (RefreshAccumulator < Interval)
	{
		return;
	}

	// 保持相位：一帧卡很久也只算错过一次刷新，不连着补画好几次。
	RefreshAccumulator = FMath::Fmod(RefreshAccumulator, Interval);

	// 目标没了（猫被销毁 / 换关卡）就重新挑 —— 「最近那只猫」的规则与控制台命令一致。
	if (!TargetBrain.IsValid())
	{
		PickBrain();
	}

	RefreshPanel();
}

void USmartNPCAgentDebugWidget::SetTargetBrain(UAIBrainComponent* InBrain)
{
	TargetBrain = InBrain;

	// 手动换目标不该等一个刷新周期。
	RefreshAccumulator = 0.f;
	RefreshPanel();
}

void USmartNPCAgentDebugWidget::PickBrain()
{
	UWorld* World = GetWorld();
	if (!World)
	{
		TargetBrain = nullptr;
		return;
	}

	const APawn* PlayerPawn = GetOwningPlayerPawn();

	UAIBrainComponent* BestBrain = nullptr;
	float BestDistSq = TNumericLimits<float>::Max();

	for (TActorIterator<APawn> It(World); It; ++It)
	{
		APawn* Pawn = *It;
		if (!Pawn)
		{
			continue;
		}

		// 先确认有大脑，再比距离：没有组件的 Pawn 不能被选中（面板上没有可显示的东西）。
		UAIBrainComponent* Brain = Pawn->FindComponentByClass<UAIBrainComponent>();
		if (!Brain)
		{
			continue;
		}

		const float DistSq = PlayerPawn
			? FVector::DistSquared(PlayerPawn->GetActorLocation(), Pawn->GetActorLocation())
			: 0.f;

		if (!BestBrain || DistSq < BestDistSq)
		{
			BestBrain = Brain;
			BestDistSq = DistSq;
		}
	}

	TargetBrain = BestBrain;
}

void USmartNPCAgentDebugWidget::RefreshPanel()
{
	UAIBrainComponent* Brain = TargetBrain.Get();
	if (!Brain)
	{
		// 没有猫：只把「没有猫」写在队列那一行，其余留空（不残留上一只猫的数据）。
		if (TitleText)
		{
			TitleText->SetText(FText::GetEmpty());
		}
		if (QueueText)
		{
			QueueText->SetText(FText::FromString(TEXT("还没有挂着大脑的猫")));
		}
		if (CallStatusText)
		{
			CallStatusText->SetText(FText::GetEmpty());
		}
		if (LastDecisionText)
		{
			LastDecisionText->SetText(FText::GetEmpty());
		}
		if (StatsText)
		{
			StatsText->SetText(FText::GetEmpty());
		}
		return;
	}

	// 一次取完快照：面板不逐项反射组件的私有状态。
	FSmartNPCAgentDebugSnapshot Snapshot;
	Brain->GetDebugSnapshot(Snapshot);

	// 计数与「最近决策」来自世界埋点子系统；它不存在时（编辑器世界）退化成空计数。
	const USmartNPCTelemetrySubsystem* Telemetry = USmartNPCTelemetrySubsystem::Get(Brain);

	if (TitleText)
	{
		TitleText->SetText(FText::FromString(FString::Printf(TEXT("Agent 面板 %s | 自主源 %s"),
			*Snapshot.NpcName, Snapshot.bAutonomous ? TEXT("开") : TEXT("关"))));
	}

	if (QueueText)
	{
		// 第一行：队列深度 + 当前链。第二行起：每个队列事件一行（id / 类型 / 档位 / 等待 / 重投）。
		FString Lines = FString::Printf(TEXT("队列 %d/%d"), Snapshot.QueueCount, Snapshot.QueueLimit);
		if (Snapshot.bChainActive)
		{
			Lines += FString::Printf(TEXT("  链 batch=#%d step=%d 事件=%d"),
				Snapshot.ActiveBatchId, Snapshot.ToolSteps, Snapshot.ActiveBatchEvents);
		}
		else
		{
			Lines += TEXT("  链 idle");
		}

		const int32 LineCount = FMath::Min(FMath::Max(1, MaxQueueLines), Snapshot.Queue.Num());
		for (int32 Index = 0; Index < LineCount; ++Index)
		{
			const FSmartNPCEventDebugLine& Event = Snapshot.Queue[Index];
			Lines += FString::Printf(TEXT("\n%s %s %s %.1fs r%d"),
				*Event.Id, *Event.Type, *Event.Disposition, Event.WaitSeconds, Event.Replays);
		}

		if (Snapshot.Queue.Num() > LineCount)
		{
			Lines += FString::Printf(TEXT("\n…还有 %d 条"), Snapshot.Queue.Num() - LineCount);
		}

		QueueText->SetText(FText::FromString(Lines));
	}

	if (CallStatusText)
	{
		CallStatusText->SetText(FText::FromString(FString::Printf(
			TEXT("状态 %s  意图 %s  调用 serial=%s 等待工具=%s"),
			Snapshot.CurrentState.IsEmpty() ? TEXT("-") : *Snapshot.CurrentState,
			Snapshot.PersistentIntent.IsEmpty() ? TEXT("-") : *Snapshot.PersistentIntent,
			*Snapshot.CallSerialText,
			Snapshot.bAwaitingTool ? TEXT("yes") : TEXT("no"))));
	}

	if (LastDecisionText)
	{
		// 只认当前这只猫的账：别的猫的决策行不会混进来（埋点按 NPC 分账）。
		FSmartNPCDecisionTrace Last;
		if (Telemetry && Telemetry->TryGetLastDecision(Snapshot.NpcName, Last))
		{
			// 摘要与 CSV 共用 CollapseTraceText；面板在被截断时补一个「…」。
			bool bOutputTruncated = false;
			FString OutputText = CollapseTraceText(Last.Output, GTraceSummaryChars, bOutputTruncated);
			if (bOutputTruncated)
			{
				OutputText += TEXT("…");
			}

			LastDecisionText->SetText(FText::FromString(FString::Printf(
				TEXT("最近决策 #%d trigger=%s events=%d tools=%d %.0fms %dtok %.6f元 %s \"%s\""),
				Last.BatchId, *Last.Trigger, Last.EventCount, Last.ToolCount, Last.LatencyMs,
				Last.PromptTokens + Last.CompletionTokens, Last.CostYuan,
				*Last.Outcome, *OutputText)));
		}
		else
		{
			LastDecisionText->SetText(FText::FromString(TEXT("最近决策 暂无")));
		}
	}

	if (StatsText)
	{
		const FSmartNPCTelemetryCounters Counters = Telemetry
			? Telemetry->GetCounters(Snapshot.NpcName)
			: FSmartNPCTelemetryCounters();

		// 平均值由总数算：埋点里只存总耗时 / 总往返 + 样本数，避免两份数字互相矛盾。
		const double AvgChainSeconds = Counters.DecisionCount > 0
			? Counters.TotalChainLatencyMs / Counters.DecisionCount / 1000.0
			: 0.0;
		const double AvgRttSeconds = Counters.RttSampleCount > 0
			? Counters.TotalRequestRttMs / Counters.RttSampleCount / 1000.0
			: 0.0;

		// 标签带 NPC 名：这些数字是「这只猫的会话」，不是世界总计。
		StatsText->SetText(FText::FromString(FString::Printf(
			TEXT("会话·%s 决策 %d 调用 %d 取消 %d 合并 %d 丢弃 %d 消费 %d 平均耗时 %.1fs 平均往返 %.1fs"),
			*Snapshot.NpcName,
			Counters.DecisionCount, Counters.CallCount, Counters.CancelCount,
			Counters.MergeCount, Counters.DropCount, Counters.ConsumedEventCount,
			AvgChainSeconds, AvgRttSeconds)));
	}
}
