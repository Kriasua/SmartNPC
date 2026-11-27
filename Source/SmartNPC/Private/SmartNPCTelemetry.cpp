// Fill out your copyright notice in the Description page of Project Settings.

#include "SmartNPCTelemetry.h"
#include "Containers/StringConv.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "Misc/DateTime.h"
#include "Misc/Paths.h"

namespace
{
	/** decisions CSV 的列顺序（改了这里就要改 WriteDecisionRow 的格式串）。 */
	const TCHAR* GDecisionCsvHeader =
		TEXT("time,t_s,npc,batch_id,trigger,disposition,events,queue_depth,cancelled,tools,calls,latency_ms,")
		TEXT("prompt_tokens,completion_tokens,cost_yuan,outcome,output");

	/** events CSV 的列顺序（改了这里就要改 WriteEventRow 的格式串）。 */
	const TCHAR* GEventCsvHeader =
		TEXT("time,t_s,npc,event_id,type,source,disposition,merge_key,wait_ms,replays,outcome,reason,queue_depth,payload");

	/**
	 * CSV 字段转义：含引号 / 逗号 / 换行的字段整段用双引号包起来，内部引号翻倍。
	 * 台词、载荷里出现逗号是常态，不转义会把一列拆成两列、整张表错位。
	 */
	FString EscapeCsvField(const FString& In)
	{
		const bool bNeedsQuotes = In.Contains(TEXT("\""))
			|| In.Contains(TEXT(","))
			|| In.Contains(TEXT("\r"))
			|| In.Contains(TEXT("\n"));

		if (!bNeedsQuotes)
		{
			return In;
		}

		FString Escaped = In;
		Escaped.ReplaceInline(TEXT("\""), TEXT("\"\""));
		return FString::Printf(TEXT("\"%s\""), *Escaped);
	}

	/** time 列：本地时间的可读格式（与文件名的时间戳同一台机器，方便对着看）。 */
	FString CsvNowText(const FDateTime& Now)
	{
		return Now.ToString(TEXT("%Y-%m-%d %H:%M:%S"));
	}
}

FString CollapseTraceText(const FString& In, int32 MaxChars, bool& bOutTruncated)
{
	FString Out = In;
	Out.ReplaceInline(TEXT("\r"), TEXT(" "));
	Out.ReplaceInline(TEXT("\n"), TEXT(" "));

	// 先压成一行再截断：反过来做的话，截断剩下的半行里还可能带着 CR/LF。
	bOutTruncated = (MaxChars > 0 && Out.Len() > MaxChars);
	if (bOutTruncated)
	{
		Out = Out.Left(MaxChars);
	}

	return Out;
}

bool USmartNPCTelemetrySubsystem::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	// 只给 Game / PIE 世界建：编辑器世界、预览世界没有 NPC 在跑。
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

USmartNPCTelemetrySubsystem* USmartNPCTelemetrySubsystem::Get(const UObject* WorldContextObject)
{
	// 用 GetWorld() 而不是 Cast<UWorld>：调用方传进来的可能是组件 / Actor，也可能已经是 World。
	UWorld* World = WorldContextObject ? WorldContextObject->GetWorld() : nullptr;
	if (!World)
	{
		return nullptr;
	}

	return World->GetSubsystem<USmartNPCTelemetrySubsystem>();
}

void USmartNPCTelemetrySubsystem::Deinitialize()
{
	// 关闭写句柄（TUniquePtr 析构 FArchive 就会 flush 并关文件）。先标记拆除，
	// 免得拆除过程中迟到的埋点又把文件重新建出来。
	bShutdown = true;

	DecisionWriter.Reset();
	EventWriter.Reset();

	Super::Deinitialize();
}

void USmartNPCTelemetrySubsystem::EnsureFilesOpen()
{
	if (bFilesOpen || bShutdown)
	{
		return;
	}

	// 先置位：打开失败也只尝试一次，不每行都去碰一次磁盘。
	bFilesOpen = true;

	// 绝对路径：日志里必须是能直接点开的路径，而不是相对引擎 Binaries 目录的 ../../..。
	const FString Directory = FPaths::ConvertRelativePathToFull(
		FPaths::ProjectSavedDir() / TEXT("SmartNPCAgent"));
	IFileManager::Get().MakeDirectory(*Directory, /*Tree=*/true);

	// 一次会话一对文件：同一秒重启也可能撞名，覆盖旧的比写进别人的表里更安全。
	const FString Stamp = FDateTime::Now().ToString(TEXT("%Y%m%d_%H%M%S"));

	DecisionCsvPath = Directory / FString::Printf(TEXT("decisions_%s.csv"), *Stamp);
	EventCsvPath = Directory / FString::Printf(TEXT("events_%s.csv"), *Stamp);

	DecisionWriter.Reset(IFileManager::Get().CreateFileWriter(*DecisionCsvPath));
	if (DecisionWriter)
	{
		WriteRow(DecisionWriter.Get(), GDecisionCsvHeader);
		UE_LOG(LogTemp, Warning, TEXT("[Agent] telemetry decisions csv=%s"), *DecisionCsvPath);
	}
	else
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] telemetry decisions csv unavailable path=%s"), *DecisionCsvPath);
	}

	EventWriter.Reset(IFileManager::Get().CreateFileWriter(*EventCsvPath));
	if (EventWriter)
	{
		WriteRow(EventWriter.Get(), GEventCsvHeader);
		UE_LOG(LogTemp, Warning, TEXT("[Agent] telemetry events csv=%s"), *EventCsvPath);
	}
	else
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] telemetry events csv unavailable path=%s"), *EventCsvPath);
	}
}

void USmartNPCTelemetrySubsystem::WriteRow(FArchive* Writer, const FString& Row) const
{
	if (!Writer)
	{
		return;
	}

	// 每条记录自带换行：表头与行、行与行之间必须断开，否则整张表会被粘成一行
	// （「一行一条记录」是这张表能被脚本读的前提）。
	const FString Line = Row + TEXT("\n");

	// UTF-8：NPC 名与台词都是中文，按 ANSI 写进 CSV 在 Excel 里会变乱码。
	const FTCHARToUTF8 Utf8(Line);
	Writer->Serialize(const_cast<ANSICHAR*>(Utf8.Get()), Utf8.Length());

	// 每行立即落盘：一次会话的行数很少，进程崩溃 / 被强杀时已写的行仍然在。
	Writer->Flush();
}

FSmartNPCTelemetryCounters& USmartNPCTelemetrySubsystem::CountersFor(const FString& NpcName)
{
	// FindOrAdd：第一次见到这只 NPC 就给它开一本账，之后只加不减。
	return CountersByNpc.FindOrAdd(NpcName);
}

void USmartNPCTelemetrySubsystem::RecordDecision(const FSmartNPCDecisionTrace& Trace)
{
	FSmartNPCTelemetryCounters& NpcCounters = CountersFor(Trace.NpcName);
	++NpcCounters.DecisionCount;
	NpcCounters.TotalChainLatencyMs += Trace.LatencyMs;

	LastDecisionByNpc.Add(Trace.NpcName, Trace);

	EnsureFilesOpen();
	WriteDecisionRow(Trace);
}

void USmartNPCTelemetrySubsystem::RecordEvent(const FSmartNPCEventTrace& Trace)
{
	FSmartNPCTelemetryCounters& NpcCounters = CountersFor(Trace.NpcName);
	++NpcCounters.EventTraceCount;

	// 三种结局各自计数：面板上的「消费 / 合并 / 丢弃」三个数字加起来 = 事件 trace 总数。
	if (Trace.Outcome == TEXT("consumed"))
	{
		++NpcCounters.ConsumedEventCount;
	}
	else if (Trace.Outcome == TEXT("merged"))
	{
		++NpcCounters.MergeCount;
	}
	else if (Trace.Outcome == TEXT("dropped"))
	{
		++NpcCounters.DropCount;
	}

	EnsureFilesOpen();
	WriteEventRow(Trace);
}

void USmartNPCTelemetrySubsystem::NoteCall(const FString& NpcName)
{
	++CountersFor(NpcName).CallCount;
}

void USmartNPCTelemetrySubsystem::NoteCancel(const FString& NpcName)
{
	++CountersFor(NpcName).CancelCount;
}

void USmartNPCTelemetrySubsystem::NoteRequestRtt(const FString& NpcName, double RttMs)
{
	FSmartNPCTelemetryCounters& NpcCounters = CountersFor(NpcName);
	++NpcCounters.RttSampleCount;
	NpcCounters.TotalRequestRttMs += RttMs;
}

bool USmartNPCTelemetrySubsystem::TryGetLastDecision(const FString& NpcName, FSmartNPCDecisionTrace& Out) const
{
	const FSmartNPCDecisionTrace* Found = LastDecisionByNpc.Find(NpcName);
	if (!Found)
	{
		return false;
	}

	Out = *Found;
	return true;
}

FSmartNPCTelemetryCounters USmartNPCTelemetrySubsystem::GetCounters(const FString& NpcName) const
{
	if (const FSmartNPCTelemetryCounters* Found = CountersByNpc.Find(NpcName))
	{
		return *Found;
	}

	// 没有记录 = 这只 NPC 这个会话还没做过任何事：给一本空账，不借用别人的数字。
	return FSmartNPCTelemetryCounters();
}

void USmartNPCTelemetrySubsystem::WriteDecisionRow(const FSmartNPCDecisionTrace& Trace)
{
	const FDateTime Now = FDateTime::Now();
	const double TimeSeconds = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;

	// 毫秒列按整数写（与面板一样）：亚毫秒精度对「这条链为什么慢」没有任何意义。
	const int32 LatencyMs = FMath::RoundToInt(Trace.LatencyMs);

	// 输出摘要压成一行、截到 80 字符：一格里放得下，也不会把一条记录断成两行。
	bool bOutputTruncated = false;
	const FString OutputSummary = CollapseTraceText(Trace.Output, 80, bOutputTruncated);

	// 列顺序与 GDecisionCsvHeader 一一对应：time,t_s,npc,batch_id,trigger,disposition,events,
	// queue_depth,cancelled,tools,calls,latency_ms,prompt_tokens,completion_tokens,cost_yuan,
	// outcome,output。
	const FString Row = FString::Printf(
		TEXT("%s,%.2f,%s,%d,%s,%s,%d,%d,%d,%d,%d,%d,%d,%d,%.6f,%s,%s"),
		*EscapeCsvField(CsvNowText(Now)),
		TimeSeconds,
		*EscapeCsvField(Trace.NpcName),
		Trace.BatchId,
		*EscapeCsvField(Trace.Trigger),
		*EscapeCsvField(Trace.BatchDisposition),
		Trace.EventCount,
		Trace.QueueDepth,
		Trace.bCancelled ? 1 : 0,
		Trace.ToolCount,
		Trace.CallCount,
		LatencyMs,
		Trace.PromptTokens,
		Trace.CompletionTokens,
		Trace.CostYuan,
		*EscapeCsvField(Trace.Outcome),
		*EscapeCsvField(OutputSummary));

	WriteRow(DecisionWriter.Get(), Row);
}

void USmartNPCTelemetrySubsystem::WriteEventRow(const FSmartNPCEventTrace& Trace)
{
	const FDateTime Now = FDateTime::Now();
	const double TimeSeconds = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;

	// 入队 → 成批的等待时长：负数只在时钟被重置时出现，按 0 记。毫秒列按整数写。
	const int32 WaitMs = FMath::RoundToInt(
		FMath::Max(0.0, (Trace.EndedAtSeconds - Trace.EnqueuedAtSeconds) * 1000.0));

	// 载荷摘要压成一行、截到 160 字符。
	bool bPayloadTruncated = false;
	const FString PayloadSummary = CollapseTraceText(Trace.Payload, 160, bPayloadTruncated);

	// 列顺序与 GEventCsvHeader 一一对应：time,t_s,npc,event_id,type,source,disposition,merge_key,
	// wait_ms,replays,outcome,reason,queue_depth,payload。
	const FString Row = FString::Printf(
		TEXT("%s,%.2f,%s,%s,%s,%s,%s,%s,%d,%d,%s,%s,%d,%s"),
		*EscapeCsvField(CsvNowText(Now)),
		TimeSeconds,
		*EscapeCsvField(Trace.NpcName),
		*EscapeCsvField(Trace.EventId),
		*EscapeCsvField(Trace.Type),
		*EscapeCsvField(Trace.Source),
		*EscapeCsvField(Trace.Disposition),
		*EscapeCsvField(Trace.MergeKey),
		WaitMs,
		Trace.Replays,
		*EscapeCsvField(Trace.Outcome),
		*EscapeCsvField(Trace.Reason),
		Trace.QueueDepth,
		*EscapeCsvField(PayloadSummary));

	WriteRow(EventWriter.Get(), Row);
}
