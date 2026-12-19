// Real model calls through the production curl client. Tool results are canned: no editor is connected.
// -live=answer|tools|cancel|resume [-session=<id>, for resume] [-model=<id>]
// and one of: -baseurl=<fake server, see live_test.py> or -keyfile=<file with a real Anthropic key>
#pragma once
#include "ScriptedTurn.h"
#include "Async/Async.h"
#include "Async/TaskGraphInterfaces.h"
#include "Containers/Ticker.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include <atomic>

// 0: passed. 1: failed. 3: bad arguments.
inline int32 RunLiveTurn(const FString& Scenario, const TCHAR* CommandLine)
{
	using namespace KismetAITestFakes;
	FString KeyFile, Key, SessionId;
	FKismetAIAgentConfig Config;
	Config.Model = TEXT("claude-haiku-5-5");
	FParse::Value(CommandLine, TEXT("model="), Config.Model);
	FParse::Value(CommandLine, TEXT("session="), SessionId);
	if (FParse::Value(CommandLine, TEXT("baseurl="), Config.ApiBaseUrl))
	{
		Key = TEXT("fake-key"); // never send a real key to another server
	}
	else if (!FParse::Value(CommandLine, TEXT("keyfile="), KeyFile) || !FFileHelper::LoadFileToString(Key, *KeyFile))
	{
		ReportLine(TEXT("RUNTIME_HOST live: needs -baseurl, or a readable -keyfile"));
		return 3;
	}
	Config.ApiKey = Key.TrimStartAndEnd();
	Config.MaxSteps = 8;
	Config.MaxRetries = 1;
	Config.EffortLevel = EEffortLevel::Low;

	FString Prompt, Expected;
	if (Scenario == TEXT("answer") || Scenario == TEXT("cancel"))
	{
		Prompt = TEXT("Do not use tools. Remember the code word PELICAN-42. Then write about 300 words on why lighthouses have stripes, and end with the code word.");
		Expected = TEXT("PELICAN-42");
	}
	else if (Scenario == TEXT("tools"))
	{
		Prompt = TEXT("Read the blueprint /Game/BP_Door and tell me the default value of its OpenAngle variable.");
		Expected = TEXT("137.5");
	}
	else if (Scenario == TEXT("resume") && !SessionId.IsEmpty())
	{
		Prompt = TEXT("Do not use tools. Which code word did I ask you to remember earlier? Answer with the code word only.");
		Expected = TEXT("PELICAN-42");
	}
	else
	{
		ReportLine(TEXT("RUNTIME_HOST live: unknown scenario, or resume without -session"));
		return 3;
	}

	TUniquePtr<FScriptedToolInvoker> Tools = MakeUnique<FScriptedToolInvoker>();
	Tools->SetResult(TEXT("read_blueprint"),
		TEXT("{\"success\":true,\"blueprint\":\"/Game/BP_Door\",\"variables\":[{\"name\":\"OpenAngle\",\"type\":\"float\",\"default\":\"137.5\"}]}"));
	const FScriptedToolInvoker& ToolLog = *Tools;
	FKismetAIAgent Agent(MoveTemp(Tools), Config);

	const double Start = FPlatformTime::Seconds();
	FCriticalSection Mutex;
	TMap<FString, int32> Counts;
	TArray<FString> Errors;
	double FirstText = 0, LastText = 0;
	std::atomic<bool> bSawText{ false };
	FOnAgentStep Step;
	Step.BindLambda([&](const FString& Type, const FString& Json)
	{
		FScopeLock Lock(&Mutex);
		++Counts.FindOrAdd(Type);
		if (Type == TEXT("error")) Errors.Add(Json);
		if (Type.Contains(TEXT("text")) && Type != TEXT("context_budget"))
		{
			LastText = FPlatformTime::Seconds() - Start;
			if (!bSawText) FirstText = LastText;
			bSawText = true;
		}
	});

	// The app's shape: the run on a worker, the main thread free to tick HTTP and game-thread tasks.
	TFuture<FString> Run = Async(EAsyncExecution::Thread, [&]() { return Agent.RunTask(Prompt, Step, TEXT(""), SessionId); });
	double AbortAt = 0;
	while (!Run.WaitFor(FTimespan::FromMilliseconds(10)))
	{
		FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
		FTSTicker::GetCoreTicker().Tick(0.01f);
		if (Scenario == TEXT("cancel") && bSawText && AbortAt == 0)
		{
			AbortAt = FPlatformTime::Seconds();
			Agent.Abort();
		}
	}
	const double End = FPlatformTime::Seconds();
	const FString Answer = Run.Get();

	TArray<FString> Events;
	for (const TPair<FString, int32>& C : Counts) Events.Add(FString::Printf(TEXT("%s:%d"), *C.Key, C.Value));
	const bool bCancel = Scenario == TEXT("cancel");
	const bool bOk = bCancel
		? AbortAt > 0 && End - AbortAt < 2.0
		: Answer.Contains(Expected) && Counts.Contains(TEXT("done"))
			&& (Scenario != TEXT("tools") || ToolLog.CountCalls(TEXT("read_blueprint")) > 0);
	ReportLine(FString::Printf(TEXT("RUNTIME_HOST live=%s ok=%d model=%s seconds=%.2f first_text=%.2f last_text=%.2f abort_to_return=%.3f tools_called=%s events=%s session=%s"),
		*Scenario, bOk, *Config.Model, End - Start, FirstText, LastText, AbortAt > 0 ? End - AbortAt : -1.0,
		*FString::Join(ToolLog.CallLog, TEXT(",")), *FString::Join(Events, TEXT(",")), *Agent.GetSessionId()));
	ReportLine(TEXT("RUNTIME_HOST answer: ") + Answer.Left(160).Replace(TEXT("\n"), TEXT(" ")));
	for (const FString& Error : Errors) ReportLine(TEXT("RUNTIME_HOST error event: ") + Error);
	return bOk ? 0 : 1;
}
