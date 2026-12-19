// One scripted model turn through the real FKismetAIAgent: no network, no key.
#pragma once
#include "Fakes/ScriptedAgentSeams.h"
#include "KismetAIEmbeddedConfig.h"
#include "KismetAIModelCatalog.h"
#include "KismetAIProviderProfile.h"
#include <cstdio>

// Shipping compiles UE_LOG out, so the result goes to stdout there.
inline void ReportLine(const FString& Line)
{
#if NO_LOGGING
	printf("%s\n", TCHAR_TO_UTF8(*Line));
	fflush(stdout);
#else
	UE_LOG(LogTemp, Display, TEXT("%s"), *Line);
#endif
}

// A scripted turn passes without any Config file, so this looks at what the run really used.
inline bool ReportConfig(const KismetAITestFakes::FScriptedModelClient& Model)
{
	const int32 Models = FKismetAIModelCatalog::Get().GetEntries().Num();
	const int32 Providers = FKismetAIProviderRegistry::Get().GetProfiles().Num();
	const int32 Prompt = Model.NumCalls() > 0 ? Model.GetRequests()[0].SystemPrompt.Len() : 0;
	const int32 Tools = Model.NumCalls() > 0 ? Model.GetRequests()[0].Tools.Num() : 0;
	const bool bLoaded = FKismetAIModelCatalog::Get().IsLoaded() && FKismetAIProviderRegistry::Get().IsLoaded() && Tools > 0;
	ReportLine(FString::Printf(TEXT("RUNTIME_HOST config=%d embedded=%d models=%d providers=%d prompt_chars=%d tools=%d"),
		bLoaded, KismetAIEmbeddedConfig::IsEmbedded(), Models, Providers, Prompt, Tools));
	return bLoaded;
}

// 0: passed. 1: the turn failed. 2: the turn passed without its Config files.
inline int32 RunScriptedTurn()
{
	using namespace KismetAITestFakes;
	const double Start = FPlatformTime::Seconds();
	FScriptedModelClient Model({ MakeTextTurn(TEXT("Scripted turn complete.")) });
	FScriptedToolInvoker Tools;
	FEventRecorder Rec;
	FKismetAIAgentConfig Config;
	Config.ApiKey = TEXT("unused");
	Config.Model = TEXT("claude-sonnet-4-6");
	Config.MaxSteps = 4;
	Config.MaxRetries = 0;
	Config.ThinkingMode = EThinkingMode::Disabled;
	FKismetAIAgent Agent(Tools, Model, Config);
	const FString Answer = Agent.RunTask(TEXT("say hello"), Rec.MakeCallback());
	const bool bOk = Answer == TEXT("Scripted turn complete.") && Model.NumCalls() == 1 && Rec.Count(TEXT("done")) == 1;
	const FString Line = FString::Printf(TEXT("RUNTIME_HOST ok=%d answer='%s' model_calls=%d events=%s ms=%.1f"),
		bOk, *Answer, Model.NumCalls(), *FString::Join(Rec.Types(), TEXT(",")), (FPlatformTime::Seconds() - Start) * 1000.0);
	ReportLine(Line);
	const bool bConfig = ReportConfig(Model);
	for (const TPair<FString, FString>& Event : Rec.Events)
	{
		if (Event.Key == TEXT("error")) UE_LOG(LogTemp, Error, TEXT("RUNTIME_HOST error event: %s"), *Event.Value);
	}
	return !bOk ? 1 : bConfig ? 0 : 2;
}
