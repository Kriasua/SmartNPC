// Fill out your copyright notice in the Description page of Project Settings.

#include "SmartNPCSelfAttributeWatchComponent.h"
#include "AIController.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "Kismet/GameplayStatics.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "SmartNPCEventBus.h"
#include "SmartNPCSelfAttributeWatch.h"

namespace
{
	/** 区域监听在监听表里的属性名。换名字要同时改表与这里。 */
	const TCHAR* GRegionAttribute = TEXT("region");
}

USmartNPCSelfAttributeWatchComponent::USmartNPCSelfAttributeWatchComponent()
{
	// 每只 AI 控制器一个：按 PollIntervalSeconds 轮询区域，而不是依赖 overlap 回调。
	PrimaryComponentTick.bCanEverTick = true;
}

void USmartNPCSelfAttributeWatchComponent::BeginPlay()
{
	Super::BeginPlay();

	const FSelfAttributeWatchRow* Row = FindSelfAttributeWatch(GRegionAttribute);
	if (!Row || Row->Condition != ESelfAttributeCondition::InOutHysteresis)
	{
		UE_LOG(LogTemp, Error,
			TEXT("[AI] self-attribute watch: no usable \"%s\" row in the watch table; region watch disabled"),
			GRegionAttribute);
		SetComponentTickEnabled(false);
		return;
	}

	// 第一帧就检查：开局站在区域里的猫也要算「进入」，不能等下一个 0.25 秒的相位。
	PollAccumulator = PollIntervalSeconds;

	UE_LOG(LogTemp, Warning,
		TEXT("[AI] self-attribute watch: region tag=%s poll=%.2fs exit_hysteresis=%.0fcm"),
		*RegionTag.ToString(), PollIntervalSeconds, Row->ExitHysteresisCm);
}

void USmartNPCSelfAttributeWatchComponent::TickComponent(float DeltaTime, ELevelTick TickType,
	FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	if (PollIntervalSeconds <= 0.f)
	{
		return;
	}

	PollAccumulator += DeltaTime;
	if (PollAccumulator < PollIntervalSeconds)
	{
		return;
	}

	// 保持相位：一帧卡了很久也只算错过了这一拍，不补发好几条区域事件。
	PollAccumulator = FMath::Fmod(PollAccumulator, PollIntervalSeconds);
	PollRegions();
}

AAIController* USmartNPCSelfAttributeWatchComponent::GetOwnerController() const
{
	return Cast<AAIController>(GetOwner());
}

void USmartNPCSelfAttributeWatchComponent::PollRegions()
{
	// 退化开关（票 08，`SmartNPC.Autonomous 0`）：关掉的是**事件源**，不是监听本身。
	// 静默清掉状态后返回 —— 不发事件，也不补发一条「离开」（猫没有走出去，是开关关掉了）。
	// 重新打开后的第一拍会重新判定「在区域内」并发 entered：这正是想要的「重启」语义
	// （退化对比要的是「没有自主事件」，不是「假装一直没进过区域」）。
	if (!IsAgentAutonomousEnabled())
	{
		RegionStates.Reset();
		LastPawn.Reset();
		return;
	}

	AAIController* Controller = GetOwnerController();
	APawn* Pawn = Controller ? Controller->GetPawn() : nullptr;
	if (!Pawn)
	{
		if (LastPawn.IsValid())
		{
			// 松手 / 还没 Possess：下一次拿到 Pawn 时重新判断，别拿旧 Pawn 的「在区域内」状态
			// 压住新 Pawn 的进入事件。
			LastPawn.Reset();
			RegionStates.Reset();
		}
		return;
	}

	if (LastPawn.Get() != Pawn)
	{
		LastPawn = Pawn;
		RegionStates.Reset();
	}

	const FSelfAttributeWatchRow* Row = FindSelfAttributeWatch(GRegionAttribute);
	if (!Row || Row->Condition != ESelfAttributeCondition::InOutHysteresis)
	{
		return;
	}

	const FVector PawnLocation = Pawn->GetActorLocation();

	TArray<AActor*> TaggedRegions;
	UGameplayStatics::GetAllActorsWithTag(this, RegionTag, TaggedRegions);

	// 先清掉已经不存在 / 不再带标签的区域。不补发「离开」：区域都没了，不是猫走出去的。
	for (int32 Index = RegionStates.Num() - 1; Index >= 0; --Index)
	{
		AActor* Region = RegionStates[Index].Region.Get();
		const bool bStillPresent = IsValid(Region)
			&& Region->ActorHasTag(RegionTag)
			&& TaggedRegions.Contains(Region);

		if (!bStillPresent)
		{
			if (RegionStates[Index].bInside)
			{
				UE_LOG(LogTemp, Warning,
					TEXT("[AI] region watch: region \"%s\" disappeared while inside; no leave event"),
					*GetNameSafe(Region));
			}
			RegionStates.RemoveAt(Index);
		}
	}

	const float ExitMargin = FMath::Max(0.f, Row->ExitHysteresisCm);

	for (AActor* Region : TaggedRegions)
	{
		if (!IsValid(Region) || Region == Pawn || Region == Controller)
		{
			continue;
		}

		FRegionState* State = RegionStates.FindByPredicate(
			[Region](const FRegionState& Candidate)
			{
				return Candidate.Region.Get() == Region;
			});

		if (!State)
		{
			FRegionState NewState;
			NewState.Region = Region;
			NewState.bInside = false;
			RegionStates.Add(NewState);
			State = &RegionStates.Last();
		}

		// 区域体只用来量尺寸：取包含非碰撞组件的包围盒，不依赖碰撞回调。
		const FBox EnterBounds = Region->GetComponentsBoundingBox(/*bNonColliding=*/true);
		if (!EnterBounds.IsValid)
		{
			continue;
		}

		// 离开阈值略大于进入阈值：水平方向各多 ExitMargin 厘米。
		// 站在边界上前后抖动时，位置会落在「实际包围盒外、扩大包围盒内」这条带子里，
		// 状态保持「在区域内」，不会 enter/leave 反复触发。
		const FBox ExitBounds = EnterBounds.ExpandBy(FVector(ExitMargin, ExitMargin, 0.f));

		const bool bInsideEnter = EnterBounds.IsInsideOrOn(PawnLocation);
		const bool bInsideExit = ExitBounds.IsInsideOrOn(PawnLocation);

		if (!State->bInside && bInsideEnter)
		{
			State->bInside = true;
			UE_LOG(LogTemp, Warning, TEXT("[AI] region entered: \"%s\" (exit hysteresis=%.0fcm)"),
				*Region->GetActorNameOrLabel(), ExitMargin);
			PublishRegionChanged(Region, *Row, /*bEntered=*/true);
		}
		else if (State->bInside && !bInsideExit)
		{
			State->bInside = false;
			UE_LOG(LogTemp, Warning, TEXT("[AI] region left: \"%s\" (outside exit bounds +%.0fcm)"),
				*Region->GetActorNameOrLabel(), ExitMargin);
			PublishRegionChanged(Region, *Row, /*bEntered=*/false);
		}
	}
}

void USmartNPCSelfAttributeWatchComponent::PublishRegionChanged(AActor* Region,
	const FSelfAttributeWatchRow& Row, bool bEntered)
{
	AAIController* Controller = GetOwnerController();
	APawn* NPC = Controller ? Controller->GetPawn() : nullptr;
	if (!NPC)
	{
		return;
	}

	const FString Payload = BuildRegionPayload(Row.Attribute, Region, bEntered);
	if (Payload.IsEmpty())
	{
		return;
	}

	USmartNPCEventBus* Bus = USmartNPCEventBus::Get(GetWorld());
	if (!Bus)
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] region event dropped: no event bus in this world"));
		return;
	}

	// Source 与 Addressee 都是自己：这是「我自己注意到我进/出了一块区域」。
	// 方向单独传给总线：它进合并键（entered / left 是两条不同的边，不能互相替换）。
	if (!Bus->PublishSelfAttributeChanged(NPC, Row.Attribute,
		bEntered ? TEXT("entered") : TEXT("left"), Payload))
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] region event dropped: %s has no subscribed brain"),
			*GetNameSafe(NPC));
	}
}

FString USmartNPCSelfAttributeWatchComponent::BuildRegionPayload(const FString& Attribute, AActor* Region,
	bool bEntered)
{
	// 字段必须与监听表 region 行的 PayloadSchema 保持一致（attribute / name / change）。
	FString Name = Region ? Region->GetActorNameOrLabel() : FString(TEXT("<none>"));
	// 与 move_to 的 target_name 同口径（32 字符）：够放一个房间名，又不让 digest 无界增长。
	if (Name.Len() > 32)
	{
		Name = Name.Left(32);
	}

	TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
	Payload->SetStringField(TEXT("attribute"), Attribute);
	Payload->SetStringField(TEXT("name"), Name);
	Payload->SetStringField(TEXT("change"), bEntered ? TEXT("entered") : TEXT("left"));

	FString Json;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Json);
	if (!FJsonSerializer::Serialize(Payload.ToSharedRef(), Writer))
	{
		UE_LOG(LogTemp, Warning, TEXT("[AI] region payload failed to serialize; event dropped"));
		return FString();
	}

	return Json;
}
