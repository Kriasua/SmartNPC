// Fill out your copyright notice in the Description page of Project Settings.

#include "SmartNPCEventBus.h"
#include "AIBrainComponent.h"
#include "SmartNPCSelfAttributeWatch.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
	/**
	 * 退化开关（票 08）：`SmartNPC.Autonomous 0` 关掉感知与自身属性两个事件源，
	 * 只留玩家说话与动作完成，退回「一问一答」做 A/B 对比。
	 *
	 * 用静态初始化注册，所以无界面（-nullrhi -game）也能设：不需要任何 Actor 先存在。
	 * 只有两个事件源读它 —— 总线本身不碰这个开关，发布者决定发不发，总线保持无策略。
	 */
	TAutoConsoleVariable<int32> GAgentAutonomousCVar(
		TEXT("SmartNPC.Autonomous"),
		1,
		TEXT("1 = NPCs also hear their autonomous event sources (perception changes, self-attribute changes such as regions).\n")
		TEXT("0 = those two sources stop publishing: only player speech and action completion reach the brain, i.e. one-question-one-answer mode.\n")
		TEXT("Blackboard facts, facing turns, the persona tick and every existing behaviour are unaffected."),
		ECVF_Default);

	/** 上次记日志时的开关状态。初值取 CVar 的默认值（开）：启动时不会先来一行「ON」。 */
	bool bAgentAutonomousLastLogged = true;

	/** 事件表：加一个来源 = 这里加一行（名字、默认档位、载荷形态）+ 一个发布点。
	 *  大脑里的分发（HandleWorldEvent）仍要加一个 case —— 怎么处理不该由表决定。 */
	struct FEventTypeRow
	{
		ESmartNPCEventType Type;
		const TCHAR* Name;
		ESmartNPCEventDisposition Disposition;
		/** 载荷是不是结构化 JSON（结构化事件的 payload 在 digest 里展开，而不是塞成转义字符串）。 */
		bool bStructuredPayload;
	};

	const TArray<FEventTypeRow>& GetEventTypeTable()
	{
		static const TArray<FEventTypeRow> Table =
		{
			// 抢占：立刻开批；若决策链还在第一次调用上飞着（还没拿到任何响应），杀掉调用、
			// 连同这条事件重开一批。已经拿到过工具结果的链不杀，退化为清出（等链结束）。
			// 玩家说话用这一档 —— 「我说话时它立刻处理，不被旧答案糊弄」。
			{ ESmartNPCEventType::PlayerSpeech,      TEXT("PlayerSpeech"),      ESmartNPCEventDisposition::Preempt,  false },

			// 分批：等下一个 Persona 节拍再和队列里的事件一起成批。看见玩家不是紧急事件，
			// 但也不能用「搭车」—— 否则没有别的触发时它可能永远不被处理。
			{ ESmartNPCEventType::PerceptionChanged, TEXT("PerceptionChanged"), ESmartNPCEventDisposition::Debounce, true  },

			// 动作完成同样分批：到达 / 失败要单独走一次推理（猫自己说「到了」或解释失败），
			// 但它不比玩家说话紧急，等下一拍与其它事件一起成批即可。
			{ ESmartNPCEventType::ActionCompleted,   TEXT("ActionCompleted"),   ESmartNPCEventDisposition::Debounce, true  },

			// 被打断：默认档位只是「表里必须有值」的兜底 —— 真正的打断由 PublishInterrupt
			// 把档位抬到 Interrupt。事件表里**没有**任何类型默认是打断（规格「五档投递」）：
			// 打断只能由显式入口触发，日常事件不该顺手杀掉一只正在推理的 NPC。
			{ ESmartNPCEventType::Interrupted,       TEXT("Interrupted"),       ESmartNPCEventDisposition::Debounce, true  },

			// 自身属性变化（首批 = 区域进出）：默认分批，与感知 / 动作完成同档。
			// 真正的档位由监听表那一行决定（PublishSelfAttributeChanged 会覆盖这里的兜底值）：
			// 没有自信号，用「搭车」的话区域事件可能永远等不到别的触发。
			{ ESmartNPCEventType::SelfAttributeChanged, TEXT("SelfAttributeChanged"), ESmartNPCEventDisposition::Debounce, true },
		};
		return Table;
	}

	const FEventTypeRow* FindEventTypeRow(ESmartNPCEventType Type)
	{
		return GetEventTypeTable().FindByPredicate(
			[Type](const FEventTypeRow& Row)
			{
				return Row.Type == Type;
			});
	}

	ESmartNPCEventDisposition DefaultDispositionFor(ESmartNPCEventType Type)
	{
		const FEventTypeRow* Row = FindEventTypeRow(Type);
		return Row ? Row->Disposition : ESmartNPCEventDisposition::Debounce;
	}

	FString ActorName(const AActor* Actor)
	{
		return Actor ? Actor->GetName() : FString(TEXT("<none>"));
	}
}

const TCHAR* LexToString(ESmartNPCEventType Type)
{
	const FEventTypeRow* Row = FindEventTypeRow(Type);
	return Row ? Row->Name : TEXT("<unknown>");
}

const TCHAR* LexToString(ESmartNPCEventDisposition Disposition)
{
	switch (Disposition)
	{
	case ESmartNPCEventDisposition::Piggyback:
		return TEXT("Piggyback");
	case ESmartNPCEventDisposition::Debounce:
		return TEXT("Debounce");
	case ESmartNPCEventDisposition::Flush:
		return TEXT("Flush");
	case ESmartNPCEventDisposition::Preempt:
		return TEXT("Preempt");
	case ESmartNPCEventDisposition::Interrupt:
		return TEXT("Interrupt");
	default:
		return TEXT("<unknown>");
	}
}

bool IsAgentAutonomousEnabled()
{
	// 两个事件源都在游戏线程上跑（感知回调 / 组件 Tick），所以只读游戏线程的值。
	const bool bEnabled = GAgentAutonomousCVar.GetValueOnGameThread() != 0;

	// 只在状态真的翻转时记一行：区域监听每 0.25 秒问一次，每次都打会把日志刷爆。
	if (bEnabled != bAgentAutonomousLastLogged)
	{
		bAgentAutonomousLastLogged = bEnabled;
		UE_LOG(LogTemp, Warning, TEXT("[Agent] autonomous event sources: %s"), bEnabled ? TEXT("ON") : TEXT("OFF"));
	}

	return bEnabled;
}

FString FSmartNPCEvent::ToDebugString() const
{
	return FString::Printf(TEXT("%s type=%s disposition=%s from=%s payload=\"%s\""),
		*Id, LexToString(Type), LexToString(Disposition), *ActorName(Source.Get()), *Payload.Left(80));
}

TSharedPtr<FJsonValue> FSmartNPCEvent::PayloadAsJson() const
{
	const FEventTypeRow* Row = FindEventTypeRow(Type);
	if (Row && Row->bStructuredPayload)
	{
		TSharedPtr<FJsonObject> Parsed;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Payload);
		if (FJsonSerializer::Deserialize(Reader, Parsed) && Parsed.IsValid())
		{
			return MakeShared<FJsonValueObject>(Parsed);
		}

		// 载荷拼坏了也不能把整批 digest 弄丢：退回字符串，模型至少能看到原文。
		UE_LOG(LogTemp, Warning, TEXT("[Agent] event=%s payload is not valid JSON: %s"), *Id, *Payload.Left(80));
	}

	return MakeShared<FJsonValueString>(Payload);
}

bool USmartNPCEventBus::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	// 只给 Game / PIE 世界建：编辑器世界、预览世界没有 NPC 在跑。
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

USmartNPCEventBus* USmartNPCEventBus::Get(UWorld* World)
{
	return World ? World->GetSubsystem<USmartNPCEventBus>() : nullptr;
}

void USmartNPCEventBus::RegisterReceiver(UAIBrainComponent* Brain)
{
	if (!Brain)
	{
		return;
	}

	for (int32 Index = Receivers.Num() - 1; Index >= 0; --Index)
	{
		if (!Receivers[Index].IsValid())
		{
			// 顺手清掉已经销毁的 NPC，避免列表越积越长。
			Receivers.RemoveAt(Index);
		}
		else if (Receivers[Index].Get() == Brain)
		{
			return;     // 幂等
		}
	}

	Receivers.Add(Brain);
	UE_LOG(LogTemp, Log, TEXT("[Agent] brain subscribed: %s (owner=%s)"),
		*Brain->GetName(), *ActorName(Brain->GetOwner()));
}

void USmartNPCEventBus::UnregisterReceiver(UAIBrainComponent* Brain)
{
	if (!Brain)
	{
		return;
	}

	Receivers.RemoveAll([Brain](const TWeakObjectPtr<UAIBrainComponent>& Candidate)
	{
		return !Candidate.IsValid() || Candidate.Get() == Brain;
	});

	UE_LOG(LogTemp, Log, TEXT("[Agent] brain unsubscribed: %s"), *Brain->GetName());
}

FSmartNPCEvent USmartNPCEventBus::MakeEvent(ESmartNPCEventType Type, AActor* Source, const FString& Payload)
{
	FSmartNPCEvent Event;
	Event.Id = FString::Printf(TEXT("evt-%04d"), NextEventId++);
	Event.Type = Type;
	Event.Disposition = DefaultDispositionFor(Type);
	Event.Source = Source;
	Event.Payload = Payload;
	Event.EnqueuedAtSeconds = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
	return Event;
}

bool USmartNPCEventBus::PublishPlayerSpeech(AActor* Speaker, AActor* Addressee, const FString& Text)
{
	// 玩家说话不合并：说了两句，同一批里两句都要到。
	return Publish(MakeEvent(ESmartNPCEventType::PlayerSpeech, Speaker, Text), Addressee);
}

bool USmartNPCEventBus::PublishPerceptionChanged(AActor* PerceivedActor, AActor* Addressee, bool bVisible, const FString& PayloadJson)
{
	FSmartNPCEvent Event = MakeEvent(ESmartNPCEventType::PerceptionChanged, PerceivedActor, PayloadJson);

	// 合并键 = 被感知者 + 是否可见（规格：感知按「来源 + 是否可见」留最新值）：
	// 「看见」与「丢失」各占一个键，同键只留最新一条，所以连续同状态的感知不会刷屏；
	// 快速进出会各留一条、按入队顺序进同一批，system prompt 规定以最后一条为准。
	// 用路径名而不是显示名：同名的 Actor 在两个流送关卡里是两件事。
	const FString SourceKey = PerceivedActor ? PerceivedActor->GetPathName() : FString(TEXT("<none>"));
	Event.MergeKey = FString::Printf(TEXT("%s|%s|%s"),
		LexToString(ESmartNPCEventType::PerceptionChanged), *SourceKey, bVisible ? TEXT("visible") : TEXT("lost"));

	return Publish(Event, Addressee);
}

bool USmartNPCEventBus::PublishActionCompleted(AActor* NPC, const FString& Action,
	const FString& TargetId, const FString& PayloadJson)
{
	FSmartNPCEvent Event = MakeEvent(ESmartNPCEventType::ActionCompleted, NPC, PayloadJson);

	// 合并键 = 动作 + 目标 id（规格：动作完成按目标 id 留最新）。
	// 把动作名也放进键里：以后 follow 之类也会完成，别让两条不同的完成通知互相替换。
	Event.MergeKey = FString::Printf(TEXT("%s|%s|%s"),
		LexToString(ESmartNPCEventType::ActionCompleted), *Action, *TargetId);

	// Source 与 Addressee 都是自己：这是「我的动作完成了」。
	return Publish(Event, NPC);
}

bool USmartNPCEventBus::PublishInterrupt(AActor* NPC, AActor* Source, const FString& PayloadJson)
{
	FSmartNPCEvent Event = MakeEvent(ESmartNPCEventType::Interrupted, Source, PayloadJson);

	// 表里没有默认的打断：档位由这条显式入口抬起来（AIStop / 以后的 UI 按钮）。
	// 不设合并键 —— 连续两次 AIStop 是两件事，不能互相替换。
	Event.Disposition = ESmartNPCEventDisposition::Interrupt;

	return Publish(Event, NPC);
}

bool USmartNPCEventBus::PublishSelfAttributeChanged(AActor* NPC, const FString& Attribute,
	const FString& Change, const FString& PayloadJson)
{
	const FString WatchedAttribute = Attribute.TrimStartAndEnd();
	FSmartNPCEvent Event = MakeEvent(ESmartNPCEventType::SelfAttributeChanged, NPC, PayloadJson);

	// 监听表是这类事件档位的权威：一行描述「属性 / 条件 / 档位 / 载荷」。
	// 发布点不硬编码档位，加一个监听 = 表里加一行 + 一个发布点。
	if (const FSelfAttributeWatchRow* Row = FindSelfAttributeWatch(WatchedAttribute))
	{
		Event.Disposition = Row->Disposition;
	}
	else
	{
		UE_LOG(LogTemp, Warning,
			TEXT("[Agent] self-attribute event has no watch row attribute=\"%s\"; using default disposition=%s"),
			*WatchedAttribute, LexToString(Event.Disposition));
	}

	// 合并键 = 类型 + 属性 + 方向（规格「自身属性变化按监听行留最新」+ 保留每条边）：
	// 只按属性合并会让同一次成批窗口里的 entered 被随后的 left 替换 —— 猫走进了区域，
	// 模型却只收到「离开」，于是没有可见反应。感知事件把 visible/lost 放进键里是同一个理由。
	Event.MergeKey = FString::Printf(TEXT("%s|%s|%s"),
		LexToString(ESmartNPCEventType::SelfAttributeChanged), *WatchedAttribute, *Change.TrimStartAndEnd());

	return Publish(Event, NPC);
}

bool USmartNPCEventBus::Publish(const FSmartNPCEvent& Event, AActor* Addressee)
{
	if (!Addressee)
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] event %s dropped: no addressee"),
			*Event.ToDebugString());
		return false;
	}

	UAIBrainComponent* Receiver = nullptr;
	for (int32 Index = Receivers.Num() - 1; Index >= 0; --Index)
	{
		UAIBrainComponent* Candidate = Receivers[Index].Get();
		if (!Candidate)
		{
			Receivers.RemoveAt(Index);
			continue;
		}

		if (Candidate->GetOwner() == Addressee)
		{
			Receiver = Candidate;
			break;
		}
	}

	if (!Receiver)
	{
		UE_LOG(LogTemp, Warning, TEXT("[Agent] event %s dropped: %s has no subscribed brain"),
			*Event.ToDebugString(), *Addressee->GetName());
		return false;
	}

	UE_LOG(LogTemp, Warning, TEXT("[Agent] publish %s to=%s"),
		*Event.ToDebugString(), *Addressee->GetName());
	UE_LOG(LogTemp, Log, TEXT("[Agent] dispatch event=%s -> %s"),
		*Event.Id, *Receiver->GetName());

	Receiver->HandleWorldEvent(Event);
	return true;
}
