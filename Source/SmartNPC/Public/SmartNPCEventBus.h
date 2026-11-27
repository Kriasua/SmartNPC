// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "SmartNPCEventBus.generated.h"

class AActor;
class UAIBrainComponent;
class FJsonValue;

/**
 * 事件类型：封闭枚举。
 *
 * 加一个来源 = 事件表里加一行（名字 / 默认档位 / 载荷形态）+ 一个发布点；大脑里的
 * 分发（HandleWorldEvent）再加一个 case —— 怎么处理事件不该由表决定。
 * 目前有「玩家说话」（抢占）、「感知变化」（分批）、「动作完成」（分批）、
 * 「自身属性变化」（区域进出，分批）与「被打断」（显式入口专用）。
 */
UENUM(BlueprintType)
enum class ESmartNPCEventType : uint8
{
	/** 玩家对 NPC 说了一句话：Payload 是原话，Source 是说话的人。 */
	PlayerSpeech	UMETA(DisplayName = "Player speech"),

	/** 感知变化：看见 / 丢失了某个 Actor。Source 是被感知者，Payload 是结构化 JSON：
	 *  看见 = {"visible":true,"target":"player:0","distance_m":6}，
	 *  丢失 = {"visible":false,"target":"player:0","last_location":"X=.. Y=.. Z=..","distance_m":30}。
	 *  distance_m 一律整数米（JSON writer 会把 double 打成 17 位有效数字，别塞小数值）。 */
	PerceptionChanged	UMETA(DisplayName = "Perception changed"),

	/** 动作完成：move_to 到达 / 失败。Source 是 NPC 自己，Payload 是结构化 JSON：
	 *  到达 = {"action":"move_to","target":"actor:3","target_name":"Cube","status":"arrived","distance_m":5}，
	 *  失败 = {..., "status":"failed","reason":"blocked"}。
	 *  工具结果不是事件：这是「启动一个跨帧动作」的完成通知，不占决策链。 */
	ActionCompleted	UMETA(DisplayName = "Action completed"),

	/** 被打断：玩家（或以后的 UI 按钮）通过显式入口强行叫停这只 NPC。
	 *  Source 是触发者（控制台命令 = 玩家 Pawn），Payload 是结构化 JSON：{"reason":"AIStop"}。
	 *  **它是唯一由发布点把档位抬到「打断」的事件**：事件表里没有任何类型默认是打断，
	 *  日常事件永远不该打断一只正在推理的 NPC。大脑收到后清空队列、丢弃被打断的整批、
	 *  取消在飞调用、让行为层走既有 idle 路径停下，然后只带这一条事件开一批。 */
	Interrupted		UMETA(DisplayName = "Interrupted"),

	/** 自身属性变化：NPC 自己的属性跨过阈值或切换状态（首批只接「进出带 Region 标签的区域」）。
	 *  Source = NPC 自己，Payload 是结构化 JSON，字段由监听表里的行定义：
	 *  区域 = {"attribute":"region","name":"Foundry","change":"entered|left"}。
	 *  默认档位来自监听表（区域 = 分批）。**它不写黑板、不改行为状态**：只是「你自己注意到
	 *  自己身上发生了一件事」，引擎不得借此启动新行为（ADR-0002）。 */
	SelfAttributeChanged	UMETA(DisplayName = "Self attribute changed"),
};

/**
 * 投递档位：一条事件到达时引擎对它的响应策略。档位不是严重性的形容词。
 * 目前「玩家说话 = 抢占」「感知变化 / 动作完成 / 自身属性变化 = 分批」
 * 「被打断 = 打断（只由显式入口抬高）」。
 */
UENUM(BlueprintType)
enum class ESmartNPCEventDisposition : uint8
{
	/** 不主动触发；等任何一次触发把它带走（没有其它事件时可能永远不被处理）。 */
	Piggyback	UMETA(DisplayName = "Piggyback"),

	/** 等到下一个 Persona 节拍，与当时队列里的事件一起成批。 */
	Debounce	UMETA(DisplayName = "Debounce"),

	/** 立刻开一批；若正在走决策链，就等这条链结束立刻开。 */
	Flush		UMETA(DisplayName = "Flush"),

	/** 立刻开一批；当前链还没收到过任何响应时杀掉调用重开，否则退化为清出。 */
	Preempt		UMETA(DisplayName = "Preempt"),

	/** 清空队列、终止当前链与在飞调用，只带这一条事件单独开一批。
	 *  事件表里**没有**默认用这一档的类型：只有显式入口（控制台 `AIStop`，以后可以加 UI 按钮）
	 *  才会发布一条被打断事件并把它抬到这一档。 */
	Interrupt	UMETA(DisplayName = "Interrupt"),
};

/** 日志 / 面板用的类型名。 */
SMARTNPC_API const TCHAR* LexToString(ESmartNPCEventType Type);

/** 日志 / 面板用的档位名。枚举顺序即强弱顺序，可直接比较大小。 */
SMARTNPC_API const TCHAR* LexToString(ESmartNPCEventDisposition Disposition);

/**
 * 退化开关（票 08）：控制台变量 `SmartNPC.Autonomous`，默认 1。
 *
 * 关掉的是两个**自主事件源**（感知变化、自身属性变化）的发布，不是感知本身：
 * 黑板上的 `IsPlayerInSight` / `LastKnownLocation`、看见时的转身、Persona 节拍都照旧，
 * 玩家说话与动作完成也照旧 —— 于是行为退回「一问一答」，正好用来做 A/B 对比。
 *
 * 调用方是两个事件源（感知回调、区域轮询），都在游戏线程上跑，所以这里读
 * `GetValueOnGameThread()`。状态真的翻转时才记一行 `[Agent] autonomous event sources: ON|OFF`
 * （区域监听每 0.25 秒问一次，每次都打会把日志刷爆）。
 */
SMARTNPC_API bool IsAgentAutonomousEnabled();

/**
 * 世界中已经发生、NPC 可能需要对之作出反应的一件事实。
 *
 * 不可变：先发生，再投递。类型来自封闭枚举；id 进日志、trace 与事件 digest，
 * 但不要求模型在决策协议里回传。工具结果不是事件 —— 它留在决策链内，作为观察回填给模型。
 */
USTRUCT(BlueprintType)
struct FSmartNPCEvent
{
	GENERATED_BODY()

	/** 事件 id（evt-0001，按发布顺序递增）。日志靠它把「发布」与「决策」串起来。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Event")
	FString Id;

	UPROPERTY(BlueprintReadOnly, Category = "Agent|Event")
	ESmartNPCEventType Type = ESmartNPCEventType::PlayerSpeech;

	/** 投递档位：由事件表（MakeEvent）按类型补上默认值。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Event")
	ESmartNPCEventDisposition Disposition = ESmartNPCEventDisposition::Debounce;

	/** 来源 Actor：玩家说话 = 说话的人；自身事件 = NPC 自己。
	 *  弱引用：事件待在队列里时不替世界续命，Actor 没了自然变空。 */
	TWeakObjectPtr<AActor> Source;

	/** 载荷。PlayerSpeech 时是玩家说的原话；感知 / 动作完成 / 自身属性变化时是结构化 JSON
	 *  （见事件类型注释，或监听表里的 PayloadSchema）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Event")
	FString Payload;

	/** 合并键：队列里同键的事件只留最新一条（空 = 不合并，全部按到达顺序保留）。
	 *  由发布点按类型决定（例如感知 = "PerceptionChanged|<被感知者>|<是否可见>"）；
	 *  玩家说话不合并 —— 玩家说了两句，两句都算数。只进日志，不进 digest。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Event")
	FString MergeKey;

	/** 入队时间：事件进入总线那一刻的世界时间（秒）。 */
	UPROPERTY(BlueprintReadOnly, Category = "Agent|Event")
	double EnqueuedAtSeconds = 0.0;

	/** 日志 / 屏幕面板用的一句话摘要。 */
	FString ToDebugString() const;

	/** 载荷写给模型看的形式：PlayerSpeech = 原话字符串；结构化事件 = 展开的 JSON 对象。
	 *  「哪些类型的载荷是 JSON」这张表也在事件总线里，加一个来源不用改 digest 代码。 */
	TSharedPtr<FJsonValue> PayloadAsJson() const;
};

/**
 * 世界级事件总线：只做「发布 + 分发」。
 *
 * 何时处理、怎么排队、怎么合并都在每只 NPC 自己的大脑里；这里的职责只有一个：
 * 让「想请求某只 NPC 做点什么」的代码必须经过事件，而不是直接开决策。
 *
 * 分发是定向的：发布者先决定这件事归谁（控制台命令 = 离玩家最近的那只猫，
 * 控制器 = 自己），总线把它交给那个 NPC 上登记过的大脑。大脑在 BeginPlay 订阅、
 * EndPlay 退订，所以「谁来处理」= 「谁订阅了」。
 */
UCLASS()
class SMARTNPC_API USmartNPCEventBus : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	/** 订阅。幂等：同一只大脑重复登记不会产生第二条投递路径。 */
	void RegisterReceiver(UAIBrainComponent* Brain);

	/** 退订（EndPlay 时调用）。 */
	void UnregisterReceiver(UAIBrainComponent* Brain);

	/** 造一条事件：补 id 与入队时间。 */
	FSmartNPCEvent MakeEvent(ESmartNPCEventType Type, AActor* Source, const FString& Payload);

	/** 发布并投递给 Addressee 这只 NPC 的大脑。
	 *  返回 false = 没人接（那只 NPC 上没有登记过的大脑，或 Addressee 为空），事件被丢弃并记日志。 */
	bool Publish(const FSmartNPCEvent& Event, AActor* Addressee);

	/** 便捷入口：造一条「玩家说话」事件并投递（两个发布点共用，避免各自拼事件）。 */
	bool PublishPlayerSpeech(AActor* Speaker, AActor* Addressee, const FString& Text);

	/** 便捷入口：造一条「感知变化」事件并投递（控制器是唯一发布点）。
	 *  PerceivedActor = 被感知者，bVisible = 看见还是丢失，PayloadJson = 结构化载荷。
	 *  合并键按「被感知者 + 是否可见」生成：同一个状态只留最新一条，连续感知不会刷屏。 */
	bool PublishPerceptionChanged(AActor* PerceivedActor, AActor* Addressee, bool bVisible, const FString& PayloadJson);

	/** 便捷入口：造一条「动作完成」事件并投递（控制器是唯一发布点）。
	 *  这个事件的来源与收件人是同一只 NPC，所以只取一个参数：Action = 工具 id（目前只有 move_to），
	 *  TargetId = 模型认识的目标 id，PayloadJson = 结构化载荷。
	 *  合并键按「动作 + 目标 id」生成：同一个目标的完成通知只留最新一条（规格「按目标 id 留最新」）。 */
	bool PublishActionCompleted(AActor* NPC, const FString& Action, const FString& TargetId,
		const FString& PayloadJson);

	/** 便捷入口：造一条「被打断」事件并投递（目前唯一的发布点是控制台 `AIStop`）。
	 *  NPC = 被叫停的那只，Source = 谁叫停（控制台命令 = 玩家 Pawn），PayloadJson = {"reason":"AIStop"}。
	 *  **这里是唯一会把档位抬到「打断」的地方**：事件表里没有默认的打断，
	 *  所以它不查默认档位，而是直接写 Interrupt —— 日常事件永远不会顺手打断一只正在推理的 NPC。 */
	bool PublishInterrupt(AActor* NPC, AActor* Source, const FString& PayloadJson);

	/** 便捷入口：造一条「自身属性变化」事件并投递（监听器是唯一发布点）。
	 *  NPC = 属性变化的那只 NPC，Attribute = 监听表里的属性名（例如 "region"），
	 *  Change = 变化方向（例如 "entered" / "left"），PayloadJson = 结构化载荷。
	 *  档位从监听表取（区域 = 分批）；合并键 = 类型 + 属性 + 方向。
	 *  **方向要进合并键**：同一次成批窗口里「进入 → 离开」是两条不同的边，只按属性合并
	 *  会让先到的 entered 被后来的 left 吃掉，猫就走进了区域却没有任何反应
	 *  （与 PerceptionChanged 把 visible/lost 放进键里同一个理由）。
	 *  没有匹配的监听行时仍发布，但记一行警告并按事件表的兜底档位走。 */
	bool PublishSelfAttributeChanged(AActor* NPC, const FString& Attribute, const FString& Change,
		const FString& PayloadJson);

	/** 取当前世界的总线；非 Game / PIE 世界（编辑器世界等）没有。 */
	static USmartNPCEventBus* Get(UWorld* World);

protected:
	/** 只给 Game / PIE 世界建：编辑器世界与预览世界没有 NPC 在跑。 */
	virtual bool DoesSupportWorldType(const EWorldType::Type WorldType) const override;

private:
	/** 订阅过的大脑。弱引用：NPC 没了自动失效，下一次发布时顺手清掉。 */
	TArray<TWeakObjectPtr<UAIBrainComponent>> Receivers;

	/** 事件 id 计数器（会话内递增）。 */
	int32 NextEventId = 1;
};
