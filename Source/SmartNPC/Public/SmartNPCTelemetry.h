// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Serialization/Archive.h"
#include "Subsystems/WorldSubsystem.h"
#include "SmartNPCTelemetry.generated.h"

/** 「最近决策 / 载荷摘要」的长度上限：面板一行与 CSV 一格的共同口径。 */
constexpr int32 GTraceSummaryChars = 40;

/**
 * 把一段文本压成一行再截断 —— 埋点与面板共用这一份，别再各写一遍。
 *
 * CR/LF 换空格：一行里带换行会让 CSV 的一条记录断成两条、也会把面板的一行撑成两块。
 * 超过 MaxChars 时截断，并通过 bOutTruncated 告诉调用方（面板据此补一个「…」）。
 */
SMARTNPC_API FString CollapseTraceText(const FString& In, int32 MaxChars, bool& bOutTruncated);

/**
 * 一条事件的一生（票 08 埋点）。
 *
 * 入队时**不写**，只在生命结束时写一行：被消费 / 被合并 / 被丢弃。
 * 三种结局加起来才解释「这条事件为什么没有产生反应」，所以 Outcome 与 Reason 各占一栏，
 * 等待时长（EndedAtSeconds - EnqueuedAtSeconds）也落在同一行里。
 */
struct FSmartNPCEventTrace
{
	FString NpcName;
	FString EventId;
	FString Type;
	FString Source;
	FString Disposition;
	FString MergeKey;
	FString Payload;

	/** 入队 / 结束的世界时间（秒）。两者相减 = 入队 → 投递的等待时长。 */
	double EnqueuedAtSeconds = 0.0;
	double EndedAtSeconds = 0.0;

	/** 回队重投次数（只有被消费 / 回队路径才有意义）。 */
	int32 Replays = 0;

	/** 写这一行那一刻的事件队列深度（合并 / 丢弃后被队列操作的深度）。 */
	int32 QueueDepth = 0;

	/** 结局：consumed | merged | dropped。 */
	FString Outcome;

	/** 原因："" | ttl | queue_full | replay_limit | replaced | requeue | interrupt | no_key。 */
	FString Reason;
};

/**
 * 一条决策链的一生（票 08 埋点）。
 *
 * 一次触发 → 一批事件 → （可选若干工具调用）→ 一个结论。一行就是这条链的全部账面：
 * 耗时、tokens、费用、工具数、调用数、结局。面板的「最近决策」读的就是最后一条。
 */
struct FSmartNPCDecisionTrace
{
	FString NpcName;

	/** 链的开始 / 结束（FPlatformTime 秒，墙钟口径，不含暂停对齐）。 */
	double StartedAtSeconds = 0.0;
	double EndedAtSeconds = 0.0;

	/** 链的总耗时（毫秒）= 结束 - 开始。 */
	double LatencyMs = 0.0;

	/** 批次编号（日志里的 batch=#N）。 */
	int32 BatchId = 0;

	/** 谁触发的这一批（成批门槛）与这批的最高档位。 */
	FString Trigger;
	FString BatchDisposition;

	/** 结局：final_answer | noop | error | aborted | cancelled | no_key。 */
	FString Outcome;

	/** 输出摘要：台词 / 工具 id / 错误原因。 */
	FString Output;

	int32 EventCount = 0;
	int32 QueueDepth = 0;
	int32 ToolCount = 0;

	/** 这条链发出去了几次模型调用（传输失败 / 被取消的调用也算 —— 它们确实发出去过）。 */
	int32 CallCount = 0;

	/** 这条链是被取消（抢占 / 打断）终结的吗。 */
	bool bCancelled = false;

	/** 链内所有调用的 usage 之和（取消的调用拿不到 usage，宁可少报）。 */
	int32 PromptTokens = 0;
	int32 CompletionTokens = 0;
	double CostYuan = 0.0;
};

/** 面板 / 会话统计用的计数器。平均值由总数算，不在这里存一份可能过期的平均。 */
struct FSmartNPCTelemetryCounters
{
	int32 DecisionCount = 0;
	int32 CallCount = 0;
	int32 CancelCount = 0;

	int32 EventTraceCount = 0;
	int32 ConsumedEventCount = 0;
	int32 MergeCount = 0;
	int32 DropCount = 0;

	double TotalChainLatencyMs = 0.0;
	double TotalRequestRttMs = 0.0;
	int32 RttSampleCount = 0;
};

/**
 * 会话级埋点（票 08）：CSV 导出 + 面板计数。
 *
 * 两个文件，第一次真要写行时才建（静置的会话不该在 Saved 里留下两个空 CSV），
 * 每行写完立即 flush —— 行数很少，进程被杀也不丢已经写下的行：
 *   Saved/SmartNPCAgent/decisions_<YYYYMMDD_HHMMSS>.csv   每条决策链一行
 *   Saved/SmartNPCAgent/events_<YYYYMMDD_HHMMSS>.csv      每条事件的一生一行
 *
 * 只在 Game / PIE 世界创建（与事件总线同一条件）：编辑器世界没有 NPC 在跑。
 * 这里**不做任何策略判断** —— 什么该埋、什么时候埋都是调用方（大脑）的事。
 * 所有方法都只在游戏线程调用（大脑与面板都在游戏线程）。
 */
UCLASS()
class SMARTNPC_API USmartNPCTelemetrySubsystem : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	/** 取当前世界的埋点；非 Game / PIE 世界或没有世界时返回 nullptr（调用方一律按「可选」处理）。 */
	static USmartNPCTelemetrySubsystem* Get(const UObject* WorldContextObject);

	virtual void Deinitialize() override;

	/** 一条事件生命结束：写一行 + 记账。只在消费 / 合并 / 丢弃时调，入队时不调。 */
	void RecordEvent(const FSmartNPCEventTrace& Trace);

	/** 一条决策链结束：写一行 + 记账。每条链只该调一次（调用方用标记兜住）。 */
	void RecordDecision(const FSmartNPCDecisionTrace& Trace);

	/** 一次真正发出去的模型调用（`ProcessRequest()` 成功之后）+1。 */
	void NoteCall(const FString& NpcName);

	/** 一次被取消的调用（抢占 / 打断）+1。 */
	void NoteCancel(const FString& NpcName);

	/** 一次调用往返的纯耗时（毫秒），用来算面板上的「平均往返」。 */
	void NoteRequestRtt(const FString& NpcName, double RttMs);

	/** 这只 NPC 最近一条决策（面板「最近决策」那一行）。没有就返回 false ——
	 *  绝不退化成「世界上最后一条决策」，否则面板会把别的猫的账记在当前这只头上。 */
	bool TryGetLastDecision(const FString& NpcName, FSmartNPCDecisionTrace& Out) const;

	/** 这只 NPC 的会话计数。没有记录（还没做过任何事）时返回全 0 计数器。 */
	FSmartNPCTelemetryCounters GetCounters(const FString& NpcName) const;

protected:
	/** 只给 Game / PIE 世界建：编辑器世界、预览世界没有 NPC 在跑。 */
	virtual bool DoesSupportWorldType(const EWorldType::Type WorldType) const override;

private:
	/** 第一次真要写行时才建目录 / 建文件 / 写表头，并把两个路径各记一行日志。 */
	void EnsureFilesOpen();

	/** 写一整行（含换行）并立刻 flush。Writer 为空时什么都不做。 */
	void WriteRow(FArchive* Writer, const FString& Row) const;

	void WriteDecisionRow(const FSmartNPCDecisionTrace& Trace);
	void WriteEventRow(const FSmartNPCEventTrace& Trace);

	/** 取（必要时创建）这只 NPC 的计数器。埋点按 NPC 分账：面板显示谁，就只算谁的账。 */
	FSmartNPCTelemetryCounters& CountersFor(const FString& NpcName);

	/** decisions_*.csv 的写句柄。TUniquePtr 在 Deinitialize 里 Reset（= 关闭并落盘）。 */
	TUniquePtr<FArchive> DecisionWriter;
	TUniquePtr<FArchive> EventWriter;

	FString DecisionCsvPath;
	FString EventCsvPath;

	/** 文件已经尝试打开过（失败也不重试，避免每行都去碰一次磁盘）。 */
	bool bFilesOpen = false;

	/** 世界已经在拆：不再重开文件（迟到的一行宁可丢掉，也不要在拆除中新建 CSV）。 */
	bool bShutdown = false;

	/** 计数按 NPC 分账（键 = CSV 里的 npc 列）。 */
	TMap<FString, FSmartNPCTelemetryCounters> CountersByNpc;

	/** 每只 NPC 最近一条决策：「最近决策」那一行必须属于面板正在显示的那只猫。 */
	TMap<FString, FSmartNPCDecisionTrace> LastDecisionByNpc;
};
