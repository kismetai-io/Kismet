// One scripted model turn through the real FKismetAIAgent: no network, no key.
#pragma once
#include "Fakes/ScriptedAgentSeams.h"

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
	UE_LOG(LogTemp, Display, TEXT("%s"), *Line);
	for (const TPair<FString, FString>& Event : Rec.Events)
	{
		if (Event.Key == TEXT("error")) UE_LOG(LogTemp, Error, TEXT("RUNTIME_HOST error event: %s"), *Event.Value);
	}
	return bOk ? 0 : 1;
}
