// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "SmartNPCEventBus.h"

/**
 * 自身属性变化（SelfAttributeChanged）的监听表。
 *
 * 一行 = 一个监听：属性、条件、默认档位、载荷。
 *   - 属性：事件载荷里的 attribute，也是发布入口用来查这一行的键（例如 "region"）。
 *   - 条件：什么算「变化」。目前只有「进出带滞回」（区域）；血量阈值下一行再加，
 *     本规格不实现。
 *   - 档位：这类事件的默认投递档位。事件总线发布时会用这一行覆盖事件表的默认值 ——
 *     表里写什么，事件就按什么走，不用在发布点硬编码。
 *   - 载荷：结构化 JSON 的字段说明（给读日志/写 prompt 的人看）。
 *
 * 加一个监听 = 这里加一行 + 一个条件评估器 + 一个发布点（大脑里仍要一个 case 与 prompt 规则）；
 * 加第二个区域不用改代码，关卡里再放一个带 Region 标签的 Actor 即可（监听器按标签动态发现区域）。
 */
enum class ESelfAttributeCondition : uint8
{
	/** 进出带滞回：进入用实际包围盒；离开要求超出水平扩大 ExitHysteresisCm 的包围盒。 */
	InOutHysteresis,
};

struct FSelfAttributeWatchRow
{
	/** 属性名（事件载荷里的 attribute）。 */
	const TCHAR* Attribute = TEXT("");

	/** 什么算「变化」。 */
	ESelfAttributeCondition Condition = ESelfAttributeCondition::InOutHysteresis;

	/** 这类事件的默认投递档位；发布入口会用它覆盖事件表的兜底值。 */
	ESmartNPCEventDisposition Disposition = ESmartNPCEventDisposition::Debounce;

	/** 载荷字段说明（只有文档作用，不进模型协议本身）。 */
	const TCHAR* PayloadSchema = TEXT("");

	/** InOutHysteresis 的离开阈值：比进入包围盒水平方向多出的距离（厘米）。
	 *  进出两个阈值不同，站在边界上抖动不会连续触发。 */
	float ExitHysteresisCm = 100.f;
};

/** 整张监听表（只读）。 */
SMARTNPC_API const TArray<FSelfAttributeWatchRow>& GetSelfAttributeWatchTable();

/** 按属性名查监听行（大小写不敏感）；没有这一行时返回 nullptr。 */
SMARTNPC_API const FSelfAttributeWatchRow* FindSelfAttributeWatch(const FString& Attribute);
