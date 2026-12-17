// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAIConnectionTest.h"
#include "KismetAIAgent.h"
#include "KismetAIApiFailure.h"
#include "KismetAILog.h"
#include "KismetAIModelClient.h"
#include "KismetAIProviderProfile.h"
#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/ScopeLock.h"

DEFINE_LOG_CATEGORY_STATIC(LogKismetAIConnectionTest, Log, All);

namespace
{
	// Room for a short reasoning pass at low effort plus the tool call.
	constexpr int32 TestMaxTokens = 2048;
	constexpr int32 MaxProviderTextChars = 240;

	struct FActiveTest
	{
		TSharedPtr<FKismetAICurlModelClient, ESPMode::ThreadSafe> Client;
		TSharedPtr<FThreadSafeBool, ESPMode::ThreadSafe> bTimedOut;
		TFuture<void> Done;
	};

	FCriticalSection ActiveLock;
	TMap<FString, FActiveTest>& ActiveTests()
	{
		static TMap<FString, FActiveTest> Tests;
		return Tests;
	}

	TArray<TSharedPtr<FJsonValue>> TestTools()
	{
		TSharedRef<FJsonObject> Word = MakeShared<FJsonObject>();
		Word->SetStringField(TEXT("type"), TEXT("string"));
		Word->SetStringField(TEXT("description"), TEXT("The word from the request."));
		TSharedRef<FJsonObject> Properties = MakeShared<FJsonObject>();
		Properties->SetObjectField(TEXT("word"), Word);
		TSharedRef<FJsonObject> Schema = MakeShared<FJsonObject>();
		Schema->SetStringField(TEXT("type"), TEXT("object"));
		Schema->SetObjectField(TEXT("properties"), Properties);
		Schema->SetArrayField(TEXT("required"), { MakeShared<FJsonValueString>(TEXT("word")) });
		TSharedRef<FJsonObject> Tool = MakeShared<FJsonObject>();
		Tool->SetStringField(TEXT("name"), KismetAIConnectionTest::ToolName);
		Tool->SetStringField(TEXT("description"), TEXT("Confirms that tool calls work. Call it once with the word from the request."));
		Tool->SetObjectField(TEXT("input_schema"), Schema);
		return { MakeShared<FJsonValueObject>(Tool) };
	}

	FKismetAIAgentConfig TestConfig(const FKismetAIAgentConfig& In)
	{
		FKismetAIAgentConfig Config = In;
		Config.MaxTokens = TestMaxTokens;
		Config.MaxTokensThinkingFloor = FMath::Min(Config.MaxTokensThinkingFloor, TestMaxTokens);
		Config.EffortLevel = EEffortLevel::Low;
		Config.bFastMode = false;
		// A manual thinking budget larger than the output limit is a 400.
		if (Config.ThinkingMode == EThinkingMode::Enabled) Config.ThinkingMode = EThinkingMode::Adaptive;
		return Config;
	}

	FKismetAIProviderCheckResult Failed(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile,
		const FModelCallOutcome& Outcome, bool bTimedOut)
	{
		using EStatus = EKismetAIProviderCheckStatus;
		const int32 Http = Outcome.HttpStatusCode;
		if (bTimedOut)
		{
			return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::TestFailed, 0, FString::Printf(
				TEXT("%s did not finish the test in time. Try again, or pick another model."), *Profile.DisplayName));
		}
		const FString Reason = KismetAIApiFailure::ReasonForOutcome(Outcome);
		if (Reason == TEXT("insufficient_credits") || Http == 402) return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::NoCredit, Http);
		if (Reason == TEXT("authentication_failed") || Http == 401) return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::KeyRejected, Http);
		if (Reason == TEXT("model_not_found")) return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::ModelNotFound, Http);
		if (Reason == TEXT("tools_unsupported")) return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::ToolsUnsupported, Http);
		if (Reason == TEXT("local_server_unreachable")) return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::ServerDown, 0);
		if (Reason == TEXT("rate_limited") || Http == 429) return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::RateLimited, Http);

		FString Text = Outcome.ErrorMessage.TrimStartAndEnd();
		if (Text.Len() > MaxProviderTextChars) Text = Text.Left(MaxProviderTextChars) + TEXT("...");
		const FString Status = Http >= 400 ? FString::Printf(TEXT(" (HTTP %d)"), Http) : FString();
		return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::TestFailed, Http, Text.IsEmpty()
			? FString::Printf(TEXT("The test request to %s failed%s. Try again, or pick another model."), *Profile.DisplayName, *Status)
			: FString::Printf(TEXT("The test request to %s failed%s: %s"), *Profile.DisplayName, *Status, *Text));
	}
}

namespace KismetAIConnectionTest
{
	FKismetAIProviderCheckResult Run(const FKismetAIAgentConfig& InConfig, IKismetAIModelClient& Client, TFunctionRef<bool()> IsTimedOut)
	{
		using EStatus = EKismetAIProviderCheckStatus;
		const FKismetAIAgentConfig Config = TestConfig(InConfig);
		const FKismetAIProviderProfile Profile = KismetAIProviders::ResolveProfile(Config);
		if (!KismetAIProviders::HasUsableKey(Config, Profile))
		{
			return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::Unchecked, 0);
		}
		const TArray<TSharedPtr<FJsonValue>> Tools = TestTools();
		const FString System = TEXT("This is a connection test. Do exactly what the user asks and nothing else.");
		TArray<FAgentMessage> Messages;
		Messages.Add(FAgentMessage::MakeText(EAgentRole::User, FString::Printf(
			TEXT("Call the %s tool once with word set to \"ready\". After you get its result, reply with the word done."), ToolName)));

		const FModelCallOutcome First = Client.Call(FModelCallRequest(Messages, Tools, System, Config), FModelCallbacks());
		if (First.Result != EModelCallResult::Success || IsTimedOut())
		{
			return Failed(Config, Profile, First, IsTimedOut());
		}
		if (!First.AssistantMessage.HasToolUse())
		{
			// An answer in text proves the key and the credit, not that a run can work.
			return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::TestFailed, First.HttpStatusCode, FString::Printf(
				TEXT("%s answered, but did not call the test tool. Kismet edits Blueprints through tools, so this model may not be able to make changes. Pick another model if it doesn't."),
				*Config.Model));
		}

		// The turn after a tool call has its own rules (Gemini's thought
		// signatures, thinking blocks), and every real run makes one.
		FAgentMessage Results;
		Results.Role = EAgentRole::User;
		for (const FAgentContentPart& Part : First.AssistantMessage.Parts)
		{
			if (Part.Type == EAgentPartType::ToolUse)
			{
				Results.Parts.Add(FAgentContentPart::MakeToolResult(Part.ToolUseId, TEXT("{\"ok\":true}"), /*bError=*/false));
			}
		}
		Messages.Add(First.AssistantMessage);
		Messages.Add(Results);
		const FModelCallOutcome Second = Client.Call(FModelCallRequest(Messages, Tools, System, Config), FModelCallbacks());
		// An empty closing answer still means the provider took the tool result.
		const bool bAccepted = Second.Result == EModelCallResult::Success
			|| KismetAIApiFailure::ReasonForOutcome(Second) == TEXT("empty_response");
		if (!bAccepted || IsTimedOut())
		{
			return Failed(Config, Profile, Second, IsTimedOut());
		}
		return KismetAIProviderCheck::MakeResult(Config, Profile, EStatus::Ok, 200);
	}

	bool RunAsync(const FKismetAIAgentConfig& InConfig, TFunction<void(const FKismetAIProviderCheckResult&)> OnDone)
	{
		const FKismetAIAgentConfig Config = FModelCallRequest::SnapshotConfig(InConfig);
		const FKismetAIProviderProfile& Profile = KismetAIProviders::ResolveProfile(Config);
		const FString Key = KismetAIProviderCheck::CacheKey(Config, Profile);
		const float Timeout = KismetAIProviders::IsSelfHosted(Profile) ? SelfHostedTimeoutSeconds : CloudTimeoutSeconds;

		const TSharedPtr<FKismetAICurlModelClient, ESPMode::ThreadSafe> Client = MakeShared<FKismetAICurlModelClient, ESPMode::ThreadSafe>(Config);
		const TSharedPtr<FThreadSafeBool, ESPMode::ThreadSafe> bTimedOut = MakeShared<FThreadSafeBool, ESPMode::ThreadSafe>(false);

		FScopeLock Guard(&ActiveLock);
		TMap<FString, FActiveTest>& Tests = ActiveTests();
		for (auto It = Tests.CreateIterator(); It; ++It)
		{
			if (It->Value.Done.IsReady()) It.RemoveCurrent();
		}
		if (Tests.Contains(Key)) return false;

		const FTSTicker::FDelegateHandle Watchdog = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda(
			[WeakClient = TWeakPtr<FKismetAICurlModelClient, ESPMode::ThreadSafe>(Client), bTimedOut](float)
			{
				if (const TSharedPtr<FKismetAICurlModelClient, ESPMode::ThreadSafe> Pinned = WeakClient.Pin())
				{
					*bTimedOut = true;
					Pinned->Cancel();
				}
				return false;
			}), Timeout);

		FActiveTest& Test = Tests.Add(Key);
		Test.Client = Client;
		Test.bTimedOut = bTimedOut;
		Test.Done = Async(EAsyncExecution::Thread, [Config, Key, Client, bTimedOut, Watchdog, OnDone = MoveTemp(OnDone)]()
		{
			FKismetAIProviderCheckCache& Cache = FKismetAIProviderCheckCache::Get();
			FKismetAIProviderCheckResult Result = Cache.CheckNow(Config);
			if (!Result.Blocks() && !*bTimedOut)
			{
				Result = Run(Config, *Client, [&bTimedOut]() { return static_cast<bool>(*bTimedOut); });
				Cache.Store(Key, Result);
			}
			FTSTicker::RemoveTicker(Watchdog);
			KISMETAI_LOG(LogKismetAIConnectionTest, Log, TEXT("%s / %s: %s (HTTP %d)"), *Result.ProviderId, *Result.Model,
				Result.Code().IsEmpty() ? TEXT("ok") : *Result.Code(), Result.HttpStatus);
			if (OnDone)
			{
				AsyncTask(ENamedThreads::GameThread, [OnDone, Result]() { OnDone(Result); });
			}
		});
		return true;
	}

	void Shutdown()
	{
		TMap<FString, FActiveTest> Tests;
		{
			FScopeLock Guard(&ActiveLock);
			Tests = MoveTemp(ActiveTests());
			ActiveTests().Reset();
		}
		for (TPair<FString, FActiveTest>& Pair : Tests)
		{
			*Pair.Value.bTimedOut = true;
			Pair.Value.Client->Cancel();
		}
		for (TPair<FString, FActiveTest>& Pair : Tests)
		{
			Pair.Value.Done.WaitFor(FTimespan::FromSeconds(10));
		}
	}
}
