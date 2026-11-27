// Fill out your copyright notice in the Description page of Project Settings.

#include "SmartNPCSelfAttributeWatch.h"

const TArray<FSelfAttributeWatchRow>& GetSelfAttributeWatchTable()
{
	static const TArray<FSelfAttributeWatchRow> Table =
	{
		// 区域进出：属性 = region；条件 = 进出 + 滞回（进用实际包围盒，出用水平扩大
		// ExitHysteresisCm 的包围盒）；档位 = 分批（没有自信号，搭车事件可能永远等不到
		// 别的触发）；载荷 = 结构化 JSON。
		// 加第二个区域不用改这一行 —— 监听器按 RegionTag 动态发现关卡里的区域 Actor。
		{
			TEXT("region"),
			ESelfAttributeCondition::InOutHysteresis,
			ESmartNPCEventDisposition::Debounce,
			TEXT("{\"attribute\":\"region\",\"name\":\"<actor label>\",\"change\":\"entered|left\"}"),
			100.f
		},
	};

	return Table;
}

const FSelfAttributeWatchRow* FindSelfAttributeWatch(const FString& Attribute)
{
	const FString Wanted = Attribute.TrimStartAndEnd();
	return GetSelfAttributeWatchTable().FindByPredicate(
		[&Wanted](const FSelfAttributeWatchRow& Row)
		{
			return FString(Row.Attribute).Equals(Wanted, ESearchCase::IgnoreCase);
		});
}
