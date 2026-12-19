// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAIVersion.h"

#include "Interfaces/IPluginManager.h"

namespace
{
	FString HostVersion;

	TArray<int32> VersionParts(const FString& Version)
	{
		FString Core = Version.TrimStartAndEnd();
		if (Core.StartsWith(TEXT("v"), ESearchCase::IgnoreCase)) Core.RightChopInline(1);
		int32 Cut;
		if (Core.FindChar('-', Cut)) Core.LeftInline(Cut);
		if (Core.FindChar('+', Cut)) Core.LeftInline(Cut);
		TArray<FString> Parts;
		Core.ParseIntoArray(Parts, TEXT("."), true);
		TArray<int32> Out;
		for (const FString& Part : Parts) Out.Add(FCString::Atoi(*Part));
		while (Out.Num() < 3) Out.Add(0);
		return Out;
	}
}

int32 KismetAIVersion::Compare(const FString& A, const FString& B)
{
	const TArray<int32> Left = VersionParts(A);
	const TArray<int32> Right = VersionParts(B);
	for (int32 Index = 0; Index < 3; ++Index)
	{
		if (Left[Index] < Right[Index]) return -1;
		if (Left[Index] > Right[Index]) return 1;
	}
	return 0;
}

void KismetAIVersion::SetForHost(const FString& Version)
{
	HostVersion = Version;
}

FString KismetAIVersion::Current()
{
	if (!HostVersion.IsEmpty()) return HostVersion;
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("KismetAI"));
	return Plugin.IsValid() ? Plugin->GetDescriptor().VersionName : FString();
}
