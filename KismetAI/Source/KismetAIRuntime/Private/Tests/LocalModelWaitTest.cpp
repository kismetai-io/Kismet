// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// What a run on a slow local server tells the user: that the model is still
// reading the prompt, that a timed-out request is being sent again, and that
// the loaded context window is too small. Plus the duration telemetry records.

#include "KismetAIModelCatalog.h"
#include "KismetAIModelDiscovery.h"
#include "KismetAIRequestBudget.h"
#include "Fakes/FixtureTransport.h"
#include "Fakes/ScriptedAgentSeams.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"

namespace KismetAILocalModelWaitTest
{
	using namespace KismetAITestFakes;
	constexpr auto Flags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;
	const TCHAR* const LocalModel = TEXT("local-wait-fixture:8b");

	FKismetAIAgentConfig WaitConfig(bool bLocal)
	{
		FKismetAIAgentConfig Config;
		Config.ApiKey = TEXT("test-key-unused");
		Config.Model = bLocal ? LocalModel : TEXT("claude-sonnet-4-6");
		Config.ProviderId = bLocal ? TEXT("ollama") : TEXT("anthropic");
		Config.ProviderBaseUrls.Add(TEXT("ollama"), TEXT("http://127.0.0.1:1"));
		Config.MaxSteps = 4;
		Config.MaxRetries = 1;
		Config.RetryBaseDelayMs = 1.0;
		Config.RetryMaxDelayMs = 1.0;
		Config.ThinkingMode = EThinkingMode::Disabled;
		return Config;
	}

	struct FSeen
	{
		TArray<FString> Order;
		TArray<TSharedPtr<FJsonObject>> Payloads;
		FOnAgentStep Callback()
		{
			return FOnAgentStep::CreateLambda([this](const FString& Type, const FString& Json)
			{
				TSharedPtr<FJsonObject> Payload;
				FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Payload);
				FString Status;
				if (Type == TEXT("model_request_status") && Payload.IsValid()) Payload->TryGetStringField(TEXT("status"), Status);
				Order.Add(Status.IsEmpty() ? Type : Type + TEXT(":") + Status);
				Payloads.Add(Payload);
			});
		}
		int32 Count(const TCHAR* Name) const
		{
			return Order.FilterByPredicate([Name](const FString& Entry) { return Entry == Name; }).Num();
		}
		FString Message(const TCHAR* Name) const
		{
			const int32 Index = Order.IndexOfByKey(FString(Name));
			FString Text;
			if (Index != INDEX_NONE && Payloads[Index].IsValid()) Payloads[Index]->TryGetStringField(TEXT("message"), Text);
			return Text;
		}
	};

	TArray<KismetAIFixtureTransport::FScriptedAttempt> TimeoutThenAnswer()
	{
		KismetAIFixtureTransport::FScriptedAttempt Timeout;
		Timeout.ExitCode = 28;
		Timeout.HttpStatus = 0;
		KismetAIFixtureTransport::FScriptedAttempt Answer;
		Answer.Bytes = KismetAIFixtureTransport::FAnthropicStreamBuilder().MessageStart().BlockStart(TEXT("text"))
			.Text(TEXT("Done.")).BlockStop().MessageEnd(TEXT("end_turn")).Bytes();
		return { Timeout, Answer };
	}

	// The catalog as it stands while Ollama has the fixture model loaded.
	struct FLoadedModel
	{
		explicit FLoadedModel(int32 Window)
		{
			FKismetAILiveModel Model;
			Model.Id = LocalModel;
			Model.LoadedContext = Window;
			FKismetAIModelCatalog::GetMutable().SetRuntimeEntries(TEXT("local-wait-test"),
				KismetAIModelsApi::MakeLocalEntries(TEXT("local-wait-test"), { Model }, {}));
		}
		~FLoadedModel() { FKismetAIModelCatalog::GetMutable().ClearRuntimeEntries(TEXT("local-wait-test")); }
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLocalWait_Status, "KismetAI.LocalModel.WaitingStatus", KismetAILocalModelWaitTest::Flags)
bool FLocalWait_Status::RunTest(const FString& Parameters)
{
	using namespace KismetAILocalModelWaitTest;
	AddExpectedError(TEXT("LLM API returned status"), EAutomationExpectedErrorFlags::Contains, 0);
	FScriptedToolInvoker Tools;
	{
		KismetAIFixtureTransport::FFixtureTransportModelClient Client(TimeoutThenAnswer());
		FSeen Seen;
		FKismetAIAgent Agent(Tools, Client, WaitConfig(true));
		TestEqual(TEXT("the retry answers"), Agent.RunTask(TEXT("hi"), Seen.Callback()), FString(TEXT("Done.")));
		const TArray<FString> Statuses = Seen.Order.FilterByPredicate([](const FString& Entry)
			{ return Entry.StartsWith(TEXT("model_request_status")) || Entry == TEXT("text_delta"); });
		TestEqual(TEXT("waiting, retrying, waiting again, output, text"), FString::Join(Statuses, TEXT(",")),
			FString(TEXT("model_request_status:waiting,model_request_status:retrying,model_request_status:waiting,model_request_status:output,text_delta")));
		TestFalse(TEXT("the retry says why"), Seen.Message(TEXT("model_request_status:retrying")).IsEmpty());
	}
	{
		KismetAIFixtureTransport::FFixtureTransportModelClient Client(TimeoutThenAnswer());
		FSeen Seen;
		FKismetAIAgent Agent(Tools, Client, WaitConfig(false));
		Agent.RunTask(TEXT("hi"), Seen.Callback());
		TestEqual(TEXT("cloud: no waiting status"), Seen.Count(TEXT("model_request_status:waiting")), 0);
		TestEqual(TEXT("cloud: no output status"), Seen.Count(TEXT("model_request_status:output")), 0);
		TestEqual(TEXT("cloud: the timeout retry is reported"), Seen.Count(TEXT("model_request_status:retrying")), 1);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLocalWait_ContextWarning, "KismetAI.LocalModel.SmallLoadedWindowWarns", KismetAILocalModelWaitTest::Flags)
bool FLocalWait_ContextWarning::RunTest(const FString& Parameters)
{
	using namespace KismetAILocalModelWaitTest;
	FScriptedToolInvoker Tools;
	auto Args = MakeShared<FJsonObject>();
	Args->SetStringField(TEXT("query"), TEXT("Door"));
	{
		// The catalog still has the generous figure, as when the user set one.
		FScriptedModelClient Client({ MakeToolTurn(TEXT("t1"), TEXT("search_assets"), Args), MakeTextTurn(TEXT("Done.")) });
		Client.LoadedContext = 4096;
		FSeen Seen;
		FKismetAIAgent Agent(Tools, Client, WaitConfig(true));
		Agent.RunTask(TEXT("hi"), Seen.Callback());
		TestEqual(TEXT("warned once in a two-request run"), Seen.Count(TEXT("context_window_warning")), 1);
		const FString Message = Seen.Message(TEXT("context_window_warning"));
		TestTrue(TEXT("names the loaded window"), Message.Contains(TEXT("4096")));
		TestTrue(TEXT("says how to raise it"), Message.Contains(TEXT("OLLAMA_CONTEXT_LENGTH=")));
		TestTrue(TEXT("asked at run start, then after each answer"), Client.ContextRefreshes == TArray<bool>({ true, false, false }));
	}
	{
		FScriptedModelClient Client({ MakeTextTurn(TEXT("Done.")) });
		Client.LoadedContext = 131072;
		FSeen Seen;
		FKismetAIAgent Agent(Tools, Client, WaitConfig(true));
		Agent.RunTask(TEXT("hi"), Seen.Callback());
		TestEqual(TEXT("a large window gets no warning"), Seen.Count(TEXT("context_window_warning")), 0);
	}
	{
		FScriptedModelClient Client({ MakeTextTurn(TEXT("Done.")) });
		FKismetAIAgent Agent(Tools, Client, WaitConfig(false));
		Agent.RunTask(TEXT("hi"), FOnAgentStep());
		TestEqual(TEXT("cloud providers are never asked"), Client.ContextRefreshes.Num(), 0);
	}
	{
		const FLoadedModel Loaded(4096);
		FScriptedModelClient Client({ MakeTextTurn(TEXT("Done.")) });
		Client.LoadedContext = 4096;
		FSeen Seen;
		AddExpectedError(TEXT("context"), EAutomationExpectedErrorFlags::Contains, 0);
		FKismetAIAgent Agent(Tools, Client, WaitConfig(true));
		Agent.RunTask(TEXT("hi"), Seen.Callback());
		TestEqual(TEXT("a prompt Ollama would cut is not sent"), Client.NumCalls(), 0);
		TestTrue(TEXT("the stop says how to raise the window"), Seen.Message(TEXT("error")).Contains(TEXT("OLLAMA_CONTEXT_LENGTH=")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLocalWait_LoadedReserve, "KismetAI.LocalModel.LoadedWindowReserve", KismetAILocalModelWaitTest::Flags)
bool FLocalWait_LoadedReserve::RunTest(const FString& Parameters)
{
	using namespace KismetAILocalModelWaitTest;
	const FLoadedModel Loaded(32768);
	TestEqual(TEXT("at most an eighth is held back"), FKismetAIContextBudget::Resolve(LocalModel, 16384).EffectiveLimit, 32768 - 4096);
	TestEqual(TEXT("a smaller request holds back less"), FKismetAIContextBudget::Resolve(LocalModel, 2048).EffectiveLimit, 32768 - 2048);

	FScriptedToolInvoker Tools;
	FScriptedModelClient Client({ MakeTextTurn(TEXT("Done.")) });
	Client.LoadedContext = 32768;
	FSeen Seen;
	FKismetAIAgent Agent(Tools, Client, WaitConfig(true));
	Agent.RunTask(TEXT("hi"), Seen.Callback());
	TestEqual(TEXT("the full instructions and tools fit a 32k window"), Client.NumCalls(), 1);
	TestEqual(TEXT("without a warning"), Seen.Count(TEXT("context_window_warning")), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLocalWait_Duration, "KismetAI.LocalModel.CallDurationInTelemetry", KismetAILocalModelWaitTest::Flags)
bool FLocalWait_Duration::RunTest(const FString& Parameters)
{
	using namespace KismetAILocalModelWaitTest;
	const FString Root = FPaths::Combine(FPlatformProcess::UserTempDir(), TEXT("KismetLocalWait"), FGuid::NewGuid().ToString(EGuidFormats::Digits));
	const FString OldRoot = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_DIAGNOSTICS_ROOT"));
	const FString OldDisable = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_DIAGNOSTICS_DISABLE"));
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_ROOT"), *Root);
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_DISABLE"), TEXT("0"));
	ON_SCOPE_EXIT
	{
		FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_ROOT"), *OldRoot);
		FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_DIAGNOSTICS_DISABLE"), *OldDisable);
		IFileManager::Get().DeleteDirectory(*Root, false, true);
	};

	KismetAIFixtureTransport::FScriptedAttempt Answer = TimeoutThenAnswer()[1];
	Answer.OnDelivered = []() { FPlatformProcess::Sleep(0.05f); };
	KismetAIFixtureTransport::FFixtureTransportModelClient Client({ Answer });
	FScriptedToolInvoker Tools;
	FKismetAIAgent Agent(Tools, Client, WaitConfig(true));
	Agent.RunTask(TEXT("hi"), FOnAgentStep());

	TArray<FString> Lines;
	FFileHelper::LoadFileToStringArray(Lines, *(Root / FString::Printf(TEXT("safe-%u.jsonl"), FPlatformProcess::GetCurrentProcessId())));
	int32 AssistantRows = 0;
	for (const FString& Line : Lines)
	{
		TSharedPtr<FJsonObject> Entry;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Line), Entry) || !Entry.IsValid()
			|| Entry->GetStringField(TEXT("event")) != TEXT("legacy_telemetry")) continue;
		const TSharedPtr<FJsonObject> Payload = Entry->GetObjectField(TEXT("payload"));
		FString Role;
		if (!Payload->TryGetStringField(TEXT("role"), Role) || Role != TEXT("assistant")) continue;
		++AssistantRows;
		TestTrue(TEXT("the row carries the call's duration"), Payload->GetNumberField(TEXT("duration_ms")) >= 50.0);
	}
	TestEqual(TEXT("one assistant row"), AssistantRows, 1);
	return true;
}
