// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// The live connection test (KismetAIConnectionTest): the two requests it
// sends and how each failure reads to the user. Network-free: scripted model.

#include "KismetAIConnectionTest.h"
#include "KismetAIAgent.h"
#include "KismetAIApiFailure.h"
#include "KismetAIProviderProfile.h"
#include "Fakes/FixtureTransport.h"
#include "Fakes/ScriptedAgentSeams.h"
#include "Misc/AutomationTest.h"

namespace KismetAIConnectionTestTest
{
	using namespace KismetAITestFakes;
	using EStatus = EKismetAIProviderCheckStatus;
	constexpr EAutomationTestFlags Flags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	FKismetAIAgentConfig ConnectionTestConfig(const TCHAR* ProviderId = TEXT("openai"), const TCHAR* Model = TEXT("gpt-6.1-sol"))
	{
		FKismetAIAgentConfig Out;
		Out.ProviderId = ProviderId;
		Out.Model = Model;
		if (const FKismetAIProviderProfile* Profile = FKismetAIProviderRegistry::Get().Find(ProviderId))
		{
			KismetAIProviders::SetApiKey(Out, Profile->KeySlot, TEXT("sk-test-key"));
		}
		return Out;
	}

	FModelCallOutcome ErrorTurn(int32 Http, const TCHAR* Type, const TCHAR* Message)
	{
		FModelCallOutcome Out;
		Out.Result = EModelCallResult::FatalError;
		Out.HttpStatusCode = Http;
		Out.ErrorType = Type;
		Out.ErrorMessage = Message;
		return Out;
	}

	FKismetAIProviderCheckResult RunWith(FScriptedModelClient& Client, bool bTimedOut = false)
	{
		return KismetAIConnectionTest::Run(ConnectionTestConfig(), Client, [bTimedOut]() { return bTimedOut; });
	}

	FKismetAIProviderCheckResult FirstFails(const FModelCallOutcome& Outcome)
	{
		FScriptedModelClient Client({ Outcome });
		return RunWith(Client);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FConnectionTest_TwoTurns,
	"KismetAI.ConnectionTest.TwoTurns", KismetAIConnectionTestTest::Flags)
bool FConnectionTest_TwoTurns::RunTest(const FString& Parameters)
{
	using namespace KismetAIConnectionTestTest;
	FScriptedModelClient Client({ MakeToolTurn(TEXT("call_1"), KismetAIConnectionTest::ToolName), MakeTextTurn(TEXT("done")) });
	const FKismetAIProviderCheckResult R = RunWith(Client);
	TestTrue(TEXT("a tool call and an answer pass"), R.Status == EStatus::Ok);
	TestEqual(TEXT("provider"), R.ProviderId, FString(TEXT("openai")));
	if (!TestEqual(TEXT("two requests"), Client.NumCalls(), 2)) return false;

	const FCapturedRequest& First = Client.GetRequests()[0];
	const FCapturedRequest& Second = Client.GetRequests()[1];
	TestEqual(TEXT("one tool is offered"), First.Tools.Num(), 1);
	TestEqual(TEXT("the output is capped"), First.MaxTokens, 2048);
	TestFalse(TEXT("no retries, so no repeated charges"), First.bWithRetry || Second.bWithRetry);
	if (!TestEqual(TEXT("the second request replays the tool call and its result"), Second.Messages.Num(), 3)) return false;
	const TArray<TSharedPtr<FJsonValue>>* Content = nullptr;
	if (!TestTrue(TEXT("a tool result message"), Second.Messages[2]->AsObject()->TryGetArrayField(TEXT("content"), Content))) return false;
	TestEqual(TEXT("the result answers the call"), (*Content)[0]->AsObject()->GetStringField(TEXT("tool_use_id")), FString(TEXT("call_1")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FConnectionTest_Failures,
	"KismetAI.ConnectionTest.Failures", KismetAIConnectionTestTest::Flags)
bool FConnectionTest_Failures::RunTest(const FString& Parameters)
{
	using namespace KismetAIConnectionTestTest;
	{
		// Anthropic refuses an empty account with a plain 400.
		const FKismetAIProviderCheckResult R = FirstFails(ErrorTurn(400, TEXT("invalid_request_error"),
			TEXT("Your credit balance is too low to access the Anthropic API.")));
		TestTrue(TEXT("a low balance is no credit"), R.Status == EStatus::NoCredit);
		TestTrue(TEXT("no credit refuses runs"), R.Blocks());
		TestFalse(TEXT("no credit links the billing page"), R.ActionUrl.IsEmpty());
	}
	// OpenAI answers 200 and puts the error in the stream.
	TestTrue(TEXT("no credits remaining"), FirstFails(ErrorTurn(200, TEXT("provider_error"),
		TEXT("You have no credits remaining"))).Status == EStatus::NoCredit);
	{
		const FKismetAIProviderCheckResult R = FirstFails(ErrorTurn(401, TEXT("authentication_error"), TEXT("invalid x-api-key")));
		TestTrue(TEXT("a rejected key"), R.Status == EStatus::KeyRejected);
		TestTrue(TEXT("the status is named"), R.Message.Contains(TEXT("HTTP 401")));
	}
	TestTrue(TEXT("Google refuses a key with a plain 400"), FirstFails(ErrorTurn(400, TEXT("provider_error"),
		TEXT("API key not valid. Please pass a valid API key."))).Status == EStatus::KeyRejected);
	TestFalse(TEXT("an in-stream key error does not show HTTP 200"), FirstFails(ErrorTurn(200, TEXT("authentication_error"),
		TEXT("bad key"))).Message.Contains(TEXT("200")));
	TestTrue(TEXT("an unknown model"), FirstFails(ErrorTurn(404, TEXT("model_not_found"), TEXT("no such model"))).Status == EStatus::ModelNotFound);
	{
		const FKismetAIProviderCheckResult R = FirstFails(ErrorTurn(0, TEXT("tools_unsupported"), TEXT("This model has no tool support.")));
		TestTrue(TEXT("no tool support"), R.Status == EStatus::ToolsUnsupported);
		TestTrue(TEXT("no tool support refuses runs"), R.Blocks());
		TestEqual(TEXT("no tool support code"), R.Code(), FString(TEXT("model_tools_unsupported")));
	}
	{
		const FKismetAIProviderCheckResult R = FirstFails(ErrorTurn(429, TEXT("rate_limit_error"), TEXT("slow down")));
		TestTrue(TEXT("rate limited"), R.Status == EStatus::RateLimited);
		TestFalse(TEXT("a rate limit never refuses"), R.Blocks());
	}
	{
		const FKismetAIProviderCheckResult R = FirstFails(ErrorTurn(503, TEXT("overloaded_error"), TEXT("The engine is busy")));
		TestTrue(TEXT("anything else is only a warning"), R.Status == EStatus::TestFailed && !R.Blocks());
		TestTrue(TEXT("the provider's own words are shown"), R.Message.Contains(TEXT("The engine is busy")));
	}
	{
		FScriptedModelClient Client({ MakeTextTurn(TEXT("ready")) });
		const FKismetAIProviderCheckResult R = RunWith(Client);
		TestTrue(TEXT("text instead of a tool call is a warning"), R.Status == EStatus::TestFailed);
		TestEqual(TEXT("and ends the test"), Client.NumCalls(), 1);
	}
	{
		// The Gemini failure: the first tool call works, the next turn is a 400.
		FScriptedModelClient Client({ MakeToolTurn(TEXT("call_1"), KismetAIConnectionTest::ToolName),
			ErrorTurn(400, TEXT("invalid_argument"), TEXT("Function call is missing a thought_signature")) });
		const FKismetAIProviderCheckResult R = RunWith(Client);
		TestTrue(TEXT("a refused tool result fails the test"), R.Status == EStatus::TestFailed);
		TestTrue(TEXT("and says why"), R.Message.Contains(TEXT("thought_signature")));
	}
	{
		FScriptedModelClient Client({ ErrorTurn(0, TEXT("cancelled"), TEXT("Cancelled")) });
		const FKismetAIProviderCheckResult R = RunWith(Client, /*bTimedOut=*/true);
		TestTrue(TEXT("a timeout is a warning"), R.Status == EStatus::TestFailed);
		TestTrue(TEXT("a timeout says so"), R.Message.Contains(TEXT("in time")));
	}
	{
		FScriptedModelClient Client({ MakeTextTurn(TEXT("never sent")) });
		FKismetAIAgentConfig NoKey = ConnectionTestConfig();
		KismetAIProviders::SetApiKey(NoKey, TEXT("openai"), FString());
		if (!KismetAIProviders::HasUsableKey(NoKey, KismetAIProviders::ResolveProfile(NoKey)))
		{
			TestTrue(TEXT("no key, no request"), KismetAIConnectionTest::Run(NoKey, Client, []() { return false; }).Status == EStatus::Unchecked);
			TestEqual(TEXT("nothing is sent without a key"), Client.NumCalls(), 0);
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FConnectionTest_NewerAnswerWins,
	"KismetAI.ConnectionTest.NewerAnswerWins", KismetAIConnectionTestTest::Flags)
bool FConnectionTest_NewerAnswerWins::RunTest(const FString& Parameters)
{
	using namespace KismetAIConnectionTestTest;
	// A free check that was already running must not hide what the live test
	// found while it ran: the free check cannot see an empty account.
	class FStoringFetcher final : public IKismetAIHttpFetcher
	{
	public:
		TFunction<void()> During;
		virtual FKismetAIHttpResponse Send(const FKismetAIHttpRequest&) override
		{
			During();
			FKismetAIHttpResponse Out;
			Out.Status = 200;
			Out.Body = TEXT(R"({"data":[{"id":"gpt-6.1-sol"}]})");
			return Out;
		}
	};
	const TSharedRef<FStoringFetcher> Fetcher = MakeShared<FStoringFetcher>();
	FKismetAIProviderCheckCache Cache(Fetcher);
	const FKismetAIAgentConfig C = ConnectionTestConfig();
	const FKismetAIProviderProfile& Profile = KismetAIProviders::ResolveProfile(C);
	Fetcher->During = [&]()
	{
		FPlatformProcess::Sleep(0.01f);
		Cache.Store(KismetAIProviderCheck::CacheKey(C, Profile), KismetAIProviderCheck::MakeResult(C, Profile, EStatus::NoCredit, 400));
	};
	Cache.CheckNow(C);
	const TOptional<FKismetAIProviderCheckResult> Kept = Cache.Lookup(C);
	TestTrue(TEXT("the live answer is kept"), Kept.IsSet() && Kept->Status == EStatus::NoCredit);

	Fetcher->During = []() {};
	Cache.CheckNow(C);
	const TOptional<FKismetAIProviderCheckResult> Later = Cache.Lookup(C);
	TestTrue(TEXT("a later free check replaces it"), Later.IsSet() && Later->Status == EStatus::Ok);
	return true;
}
