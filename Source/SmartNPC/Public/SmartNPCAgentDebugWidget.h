// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Blueprint/UserWidget.h"
#include "SmartNPCAgentDebugWidget.generated.h"

class UAIBrainComponent;
class UTextBlock;

/**
 * Agent 调试面板的 **C++ 基类**（票 08），Abstract —— 与 `UHealthWidgetBase` 同一先例：
 * 逻辑在 C++，可放置的实例是它的蓝图子类。
 *
 * WBP 资产由人在编辑器里做（父类选本类，例如 `WBP_SmartNPCAgentDebug`）；这里只有逻辑：
 * 找一个「离玩家最近、挂着大脑的猫」（与控制台命令同一条规则），每 `RefreshIntervalSeconds`
 * 取一次快照，把五行文字写进绑定好的 TextBlock。
 *
 * 五个 TextBlock 全部是**可选**绑定：`TitleText` / `QueueText` / `CallStatusText` /
 * `LastDecisionText` / `StatsText`。半成品 WBP（只拖了一个框）不该崩，只缺哪一行就少哪一行；
 * 五个都没绑时 `NativeConstruct` 会记**一条**警告，把期望的名字写清楚 —— 否则「面板一片空白」
 * 会被误判成 C++ 没生效。
 *
 * 空闲代价：一个被节流的 Tick + 几次字符串拼接；没有模型调用，也不轮询任何子系统。
 */
UCLASS(Abstract)
class SMARTNPC_API USmartNPCAgentDebugWidget : public UUserWidget
{
	GENERATED_BODY()

public:
	/** 手动指定要显示哪只大脑（不指定就自动挑「离玩家最近的那只」）。 */
	UFUNCTION(BlueprintCallable, Category = "AI|Agent")
	void SetTargetBrain(UAIBrainComponent* InBrain);

	/** 当前显示的大脑。弱引用：猫没了自然失效，下一次 Tick 重新挑。 */
	UPROPERTY(BlueprintReadWrite, Category = "AI|Agent")
	TWeakObjectPtr<UAIBrainComponent> TargetBrain;

protected:
	virtual void NativeConstruct() override;
	virtual void NativeTick(const FGeometry& MyGeometry, float InDeltaTime) override;

	// ---- 五行文字（WBP 里的 TextBlock 名字必须与这里一致；全部可选）----

	/** 标题：`Agent 面板 <NPC名> | 自主源 开/关` */
	UPROPERTY(meta = (BindWidgetOptional))
	UTextBlock* TitleText = nullptr;

	/** 队列：第一行是 `队列 3/32 链 idle`，之后每个队列事件一行。 */
	UPROPERTY(meta = (BindWidgetOptional))
	UTextBlock* QueueText = nullptr;

	/** 调用状态：当前行为状态 / 持久意图 / 在飞调用代号 / 是否在等工具。 */
	UPROPERTY(meta = (BindWidgetOptional))
	UTextBlock* CallStatusText = nullptr;

	/** 最近一条决策（来自埋点）：批号、触发档位、事件数、工具数、耗时、tokens、费用、结局、输出。 */
	UPROPERTY(meta = (BindWidgetOptional))
	UTextBlock* LastDecisionText = nullptr;

	/** 会话计数：决策 / 调用 / 取消 / 合并 / 丢弃 / 消费 + 平均耗时与往返。 */
	UPROPERTY(meta = (BindWidgetOptional))
	UTextBlock* StatsText = nullptr;

	/** 刷新周期（秒）。0.25 秒够看，又不至于每帧拼字符串。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent", meta = (ClampMin = "0.05", ClampMax = "5.0"))
	float RefreshIntervalSeconds = 0.25f;

	/** 队列最多显示几行（超出的行数在最后一行提示还有多少条）。 */
	UPROPERTY(EditDefaultsOnly, Category = "AI|Agent", meta = (ClampMin = "1", ClampMax = "64"))
	int32 MaxQueueLines = 8;

private:
	/** 重新挑目标：离玩家最近、挂着 UAIBrainComponent 的 Pawn（与控制台命令同一条规则）。 */
	void PickBrain();

	/** 取一次快照并写进五个文本块（空的就跳过）。 */
	void RefreshPanel();

	/** 距离上一次刷新累积了多久。 */
	float RefreshAccumulator = 0.f;
};
