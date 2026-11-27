// Copyright Epic Games, Inc. All Rights Reserved.

#include "SmartNPC.h"
#include "Modules/ModuleManager.h"
#include "HAL/IConsoleManager.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Kismet/GameplayStatics.h"
#include "GameFramework/Pawn.h"
#include "SteampunkCatNPC.h"
#include "AIBrainComponent.h"
#include "SmartNPCEventBus.h"

IMPLEMENT_PRIMARY_GAME_MODULE( FDefaultGameModuleImpl, SmartNPC, "SmartNPC" );

/**
 * M1-1 · 控制台输入通道（方案 C：先控制台跑通链路，中文输入问题留到 UMG 阶段解决）
 *
 * 用法：游戏内按 `~` 打开控制台，输入
 *     AIChat hello
 *     AIChat "write a bubble sort"     ← 多词必须加引号，否则只有第一个词会被收进来
 *
 * 行为：
 *   1) 把参数拼回一句话；
 *   2) 在场景里找离玩家最近、且身上挂着 UAIBrainComponent 的 ASteampunkCatNPC
 *      （场景里有两只猫时，这条规则保证你命令的是"你面前那只"，而不是看迭代顺序碰运气）；
 *   3) 把这句话作为一条「玩家说话」事件发布到世界事件总线，定向投给那只猫；
 *      猫的大脑订阅了总线，把事件排进自己的队列，再按投递档位开决策；
 *   4) 若没有任何对象绑定 OnLLMChatFinished，打印一条提示——否则回复会"悄无声息"，
 *      容易被误判成网络或 key 的问题。
 *
 * 回复怎么显示：OnLLMChatFinished 是动态多播委托，**只能绑 UFUNCTION，不能绑 lambda**
 *   （AddLambda/AddWeakLambda 只存在于非动态委托上）。所以显示交给绑定方：
 *   在猫的蓝图里 "Bind Event to On LLM Chat Finished" → Print String。
 *
 * 为什么用静态控制台命令，而不是 UFUNCTION(Exec)：
 *   Exec 只会被「本地玩家 Possess 的那个 Pawn」收到，所以它必须挂在玩家 Pawn 的类上。
 *   本项目的 GlobalDefaultGameMode 是第三方蓝图 GM_SteampunkCat_C，玩家的 Pawn 类型存在
 *   蓝图资产里，无法确认它是否派生自 AMyCharacter —— 挂错类就完全收不到输入，还很难查。
 *   静态命令与 Pawn 类型无关。
 */
namespace SmartNPCChatCommand
{
	void PrintToScreen(const FString& Line, const FColor& Color, const TCHAR* LogTag = TEXT("AIChat"))
	{
		if (GEngine)
		{
			GEngine->AddOnScreenDebugMessage(-1, 10.f, Color, Line);
		}
		UE_LOG(LogTemp, Warning, TEXT("[%s] %s"), LogTag, *Line);
	}

	/** 控制台命令没有 World 参数，从引擎的世界上下文里取当前运行的 Game/PIE 世界。 */
	UWorld* FindGameWorld()
	{
		if (!GEngine)
		{
			return nullptr;
		}

		for (const FWorldContext& Context : GEngine->GetWorldContexts())
		{
			if (Context.WorldType == EWorldType::Game || Context.WorldType == EWorldType::PIE)
			{
				if (UWorld* World = Context.World())
				{
					return World;
				}
			}
		}

		return nullptr;
	}

	/** 离玩家最近、且身上挂着大脑的那只猫：「你面前那只」，而不是看迭代顺序碰运气。
	 *  没有猫 / 每只猫都没大脑都返回 nullptr，由调用方给各自的提示文案。
	 *  AIChat 与 AIStop 共用这一条选择规则（不然「叫停的是哪只猫」会和「说话的是哪只猫」不一致）。 */
	ASteampunkCatNPC* FindNearestCatWithBrain(UWorld* World, APawn* PlayerPawn, UAIBrainComponent*& OutBrain)
	{
		ASteampunkCatNPC* BestCat = nullptr;
		UAIBrainComponent* BestBrain = nullptr;
		float BestDistSq = TNumericLimits<float>::Max();

		for (TActorIterator<ASteampunkCatNPC> It(World); It; ++It)
		{
			ASteampunkCatNPC* Cat = *It;
			if (!Cat)
			{
				continue;
			}

			// 先确认有大脑，再比距离：没有组件的猫不能被选中（命令发过去也没人接）。
			UAIBrainComponent* Brain = Cat->FindComponentByClass<UAIBrainComponent>();
			if (!Brain)
			{
				continue;
			}

			const float DistSq = PlayerPawn
				? FVector::DistSquared(PlayerPawn->GetActorLocation(), Cat->GetActorLocation())
				: 0.f;

			if (!BestCat || DistSq < BestDistSq)
			{
				BestCat = Cat;
				BestBrain = Brain;
				BestDistSq = DistSq;
			}
		}

		OutBrain = BestBrain;
		return BestCat;
	}
}

static void SmartNPCAIChatCommand(const TArray<FString>& Args)
{
	using namespace SmartNPCChatCommand;

	const FString Text = FString::Join(Args, TEXT(" ")).TrimStartAndEnd();
	if (Text.IsEmpty())
	{
		PrintToScreen(TEXT("usage: AIChat <text>   (multi-word text needs quotes)"), FColor::Yellow);
		return;
	}

	UWorld* World = FindGameWorld();
	if (!World)
	{
		PrintToScreen(TEXT("no game world — start PIE or run the game first"), FColor::Yellow);
		return;
	}

	APawn* PlayerPawn = UGameplayStatics::GetPlayerPawn(World, 0);

	UAIBrainComponent* BestBrain = nullptr;
	ASteampunkCatNPC* BestCat = FindNearestCatWithBrain(World, PlayerPawn, BestBrain);

	if (!BestCat || !BestBrain)
	{
		PrintToScreen(TEXT("no ASteampunkCatNPC with a UAIBrainComponent in this world "
			"(add the component to the cat Blueprint first)"), FColor::Yellow);
		return;
	}

	PrintToScreen(FString::Printf(TEXT("-> %s: %s"), *BestCat->GetName(), *Text), FColor::Cyan);

	if (!BestBrain->OnLLMChatFinished.IsBound())
	{
		PrintToScreen(TEXT("note: nothing is bound to OnLLMChatFinished — the reply will be "
			"stored but never shown. Bind it to a Print String in the cat Blueprint."), FColor::Yellow);
	}

	// 入口是事件：命令只负责「找到那只猫 + 发布玩家说话事件」，
	// 排队与开决策都是订阅方（大脑）的事。事件 id 会出现在 [Agent] 日志里，和决策日志对得上。
	USmartNPCEventBus* Bus = USmartNPCEventBus::Get(World);
	if (!Bus)
	{
		PrintToScreen(TEXT("event bus is not available in this world"), FColor::Yellow);
		return;
	}

	if (!Bus->PublishPlayerSpeech(PlayerPawn, BestCat, Text))
	{
		PrintToScreen(FString::Printf(TEXT("event dropped: %s has no subscribed brain"), *BestCat->GetName()),
			FColor::Yellow);
	}
}

/**
 * 票 07 · 硬打断：`AIStop`
 *
 * 用途：紧急叫停。无论猫在走路、在推理、还是已经排了几条消息，都立刻停下 ——
 *   1) 队列里的事件全部清空丢弃（不回队、不重投）；
 *   2) 在飞的模型调用取消（迟到的回调按调用代号丢弃）；
 *   3) 行为层强制走既有 idle 路径（清目标 + 写 Default），这是引擎唯一的写行为权限；
 *   4) 只带这一条「被打断」事件单独开一批，system prompt 会告诉它「刚刚被强行打断，上一轮作废」。
 *
 * 与 `AIChat` 同一条选择规则：离玩家最近、且挂着大脑的那只猫。
 * 打断不是日常事件 —— 事件表里没有默认的打断，只有这条显式入口会把档位抬到 Interrupt。
 */
static void SmartNPCAIStopCommand(const TArray<FString>& Args)
{
	using namespace SmartNPCChatCommand;
	const TCHAR* LogTag = TEXT("AIStop");

	UWorld* World = FindGameWorld();
	if (!World)
	{
		PrintToScreen(TEXT("no game world — start PIE or run the game first"), FColor::Yellow, LogTag);
		return;
	}

	APawn* PlayerPawn = UGameplayStatics::GetPlayerPawn(World, 0);

	UAIBrainComponent* BestBrain = nullptr;
	ASteampunkCatNPC* BestCat = FindNearestCatWithBrain(World, PlayerPawn, BestBrain);

	if (!BestCat || !BestBrain)
	{
		PrintToScreen(TEXT("no ASteampunkCatNPC with a UAIBrainComponent in this world "
			"(add the component to the cat Blueprint first)"), FColor::Yellow, LogTag);
		return;
	}

	PrintToScreen(FString::Printf(TEXT("-> %s: hard stop"), *BestCat->GetName()), FColor::Cyan, LogTag);

	USmartNPCEventBus* Bus = USmartNPCEventBus::Get(World);
	if (!Bus)
	{
		PrintToScreen(TEXT("event bus is not available in this world"), FColor::Yellow, LogTag);
		return;
	}

	// 载荷是结构化 JSON（事件表里 Interrupted = 结构化）：digest 里会把它展开成对象，
	// 模型看到 reason=AIStop，system prompt 另有「刚刚被强行打断」的明确提示。
	const FString Payload = TEXT("{\"reason\":\"AIStop\"}");

	if (!Bus->PublishInterrupt(BestCat, PlayerPawn, Payload))
	{
		PrintToScreen(FString::Printf(TEXT("event dropped: %s has no subscribed brain"), *BestCat->GetName()),
			FColor::Yellow, LogTag);
	}
}

/**
 * M2 之前的调试命令：让"离玩家最近的那只猫"转身朝玩家开一枪。
 *
 * 用途：猫的攻击蒙太奇已经从行为树里摘掉（友方化之后不再自动攻击），
 * 但伤害链路（射线 → ApplyPointDamage → Event AnyDamage → HealthComponent → 血条）
 * 仍然需要一条触发路径来验证。
 */
static void SmartNPCAIFireCommand(const TArray<FString>& Args)
{
	using namespace SmartNPCChatCommand;

	UWorld* World = FindGameWorld();
	if (!World)
	{
		PrintToScreen(TEXT("no game world — start PIE first"), FColor::Yellow);
		return;
	}

	APawn* PlayerPawn = UGameplayStatics::GetPlayerPawn(World, 0);

	ASteampunkCatNPC* BestCat = nullptr;
	float BestDistSq = TNumericLimits<float>::Max();

	for (TActorIterator<ASteampunkCatNPC> It(World); It; ++It)
	{
		ASteampunkCatNPC* Cat = *It;
		if (!Cat)
		{
			continue;
		}

		const float DistSq = PlayerPawn
			? FVector::DistSquared(PlayerPawn->GetActorLocation(), Cat->GetActorLocation())
			: 0.f;

		if (!BestCat || DistSq < BestDistSq)
		{
			BestCat = Cat;
			BestDistSq = DistSq;
		}
	}

	if (!BestCat)
	{
		PrintToScreen(TEXT("no ASteampunkCatNPC in this world"), FColor::Yellow);
		return;
	}

	// FireLaser() 沿 Actor 前向发射，所以先让猫面向玩家，否则大概率打不中。
	if (PlayerPawn)
	{
		const FVector ToPlayer = PlayerPawn->GetActorLocation() - BestCat->GetActorLocation();
		BestCat->SetActorRotation(FRotator(0.f, ToPlayer.Rotation().Yaw, 0.f));
	}

	PrintToScreen(FString::Printf(TEXT("%s fires at %s"),
		*BestCat->GetName(), PlayerPawn ? *PlayerPawn->GetName() : TEXT("<no player>")), FColor::Orange);

	BestCat->FireLaser();
}

static FAutoConsoleCommand GSmartNPCAIFireCommand(
	TEXT("AIFire"),
	TEXT("Debug: the nearest cat turns to the player and fires its laser once."),
	FConsoleCommandWithArgsDelegate::CreateStatic(&SmartNPCAIFireCommand));

static FAutoConsoleCommand GSmartNPCAIChatCommand(
	TEXT("AIChat"),
	TEXT("Send one line of text to the nearest cat NPC's LLM brain. "
		"e.g. AIChat \"write a bubble sort\""),
	FConsoleCommandWithArgsDelegate::CreateStatic(&SmartNPCAIChatCommand));

static FAutoConsoleCommand GSmartNPCAIStopCommand(
	TEXT("AIStop"),
	TEXT("Hard interrupt: the nearest cat drops every queued event, drops the in-flight batch, "
		"cancels the pending call and is forced back to idle, then answers with one line."),
	FConsoleCommandWithArgsDelegate::CreateStatic(&SmartNPCAIStopCommand));
