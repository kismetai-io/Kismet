// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// The pre-run provider check (KismetAIProviderCheck): how list and balance
// answers map to a status, a message and a run_blocked code, and the cache
// a launch reads. Network-free: every request goes to FFixtureHttpFetcher.

#include "KismetAIProviderCheck.h"
#include "KismetAIAgent.h"
#include "KismetAIDiagnostics.h"
#include "KismetAIProviderProfile.h"
#include "Fakes/FixtureTransport.h"
#include "Dom/JsonObject.h"
#include "Misc/AutomationTest.h"

namespace KismetAIProviderCheckTest
{
	using KismetAIFixtureTransport::FFixtureHttpFetcher;
	constexpr EAutomationTestFlags Flags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	const FKismetAIProviderProfile& CheckedProfile(const TCHAR* Id)
	{
		const FKismetAIProviderProfile* Found = FKismetAIProviderRegistry::Get().Find(Id);
		check(Found);
		return *Found;
	}

	FKismetAIAgentConfig ConfigFor(const TCHAR* ProviderId, const TCHAR* Model)
	{
		FKismetAIAgentConfig Config;
		Config.ProviderId = ProviderId;
		Config.Model = Model;
		const FKismetAIProviderProfile& P = CheckedProfile(ProviderId);
		if (!P.KeySlot.IsEmpty())
		{
			KismetAIProviders::SetApiKey(Config, P.KeySlot, TEXT("sk-test-key"));
		}
		if (P.bLocal)
		{
			// Never the user's OLLAMA_BASE_URL / LMSTUDIO_BASE_URL.
			Config.ProviderBaseUrls.Add(ProviderId, P.BaseUrl);
		}
		return Config;
	}

	FKismetAIProviderCheckResult Check(const TCHAR* ProviderId, const TCHAR* Model, FFixtureHttpFetcher& Fetcher)
	{
		return KismetAIProviderCheck::Run(ConfigFor(ProviderId, Model), CheckedProfile(ProviderId), Fetcher);
	}

	const TCHAR* OpenAIList = TEXT(R"({"object":"list","data":[{"id":"gpt-6.1-sol","created":1760000000},{"id":"gpt-6.2-astra","created":1765000000}]})");
	const TCHAR* AnthropicModelsBody = TEXT(R"({"data":[{"id":"claude-opus-5-5-20261101","display_name":"Claude Opus 5.5","created_at":"2026-11-01T00:00:00Z"}]})");
	const TCHAR* DeepSeekList = TEXT(R"({"object":"list","data":[{"id":"deepseek-chat"},{"id":"deepseek-reasoner"}]})");
	const TCHAR* OllamaList = TEXT(R"({"models":[{"name":"qwen3:latest","model":"qwen3:latest"},{"name":"gemma2:2b","model":"gemma2:2b"}]})");
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FProviderCheck_HttpStatuses,
	"KismetAI.ProviderCheck.HttpStatuses", KismetAIProviderCheckTest::Flags)
bool FProviderCheck_HttpStatuses::RunTest(const FString& Parameters)
{
	using namespace KismetAIProviderCheckTest;
	const FString Url = TEXT("https://api.openai.com/v1/models");

	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(Url, 401, TEXT(R"({"error":{"message":"Incorrect API key provided"}})"));
		const FKismetAIProviderCheckResult R = Check(TEXT("openai"), TEXT("gpt-6.1-sol"), Fetcher);
		TestTrue(TEXT("401 is a rejected key"), R.Status == EKismetAIProviderCheckStatus::KeyRejected);
		TestTrue(TEXT("a rejected key refuses the run"), R.Blocks());
		TestEqual(TEXT("401 code"), R.Code(), FString(TEXT("provider_key_rejected")));
		TestEqual(TEXT("401 message names the provider and the next step"), R.Message,
			FString(TEXT("OpenAI rejected the API key (HTTP 401). Check the key in Settings, or create a new one.")));
		TestEqual(TEXT("401 links the key page"), R.ActionUrl, CheckedProfile(TEXT("openai")).KeyUrl);
		TestEqual(TEXT("the key is sent with the list request"), Fetcher.Requests.Num(), 1);
	}
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(Url, 403, TEXT("{}"));
		TestEqual(TEXT("403 is a rejected key too"), Check(TEXT("openai"), TEXT("gpt-6.1-sol"), Fetcher).Code(), FString(TEXT("provider_key_rejected")));
	}
	for (const bool bBadKey : { true, false })
	{
		// Google answers 400 for a bad key and for any other bad request.
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(TEXT("https://generativelanguage.googleapis.com/v1beta/models?pageSize=1000"), 400, bBadKey
			? TEXT(R"({"error":{"code":400,"message":"API key not valid.","status":"INVALID_ARGUMENT","details":[{"reason":"API_KEY_INVALID"}]}})")
			: TEXT(R"({"error":{"code":400,"message":"Bad page size.","status":"INVALID_ARGUMENT"}})"));
		const FKismetAIProviderCheckResult R = Check(TEXT("google"), TEXT("gemini-4-carbon"), Fetcher);
		TestEqual(TEXT("only a 400 naming the key is a rejected key"), R.Status == EKismetAIProviderCheckStatus::KeyRejected, bBadKey);
	}
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(Url, 402, TEXT("{}"));
		const FKismetAIProviderCheckResult R = Check(TEXT("openai"), TEXT("gpt-6.1-sol"), Fetcher);
		TestEqual(TEXT("402 code"), R.Code(), FString(TEXT("provider_no_credit")));
		TestTrue(TEXT("no credit refuses the run"), R.Blocks());
		TestEqual(TEXT("402 message"), R.Message, FString(TEXT("Your OpenAI account has no credit left. Add credit, then send your message again.")));
		TestEqual(TEXT("402 links the billing page"), R.ActionUrl, CheckedProfile(TEXT("openai")).BillingUrl);
		TestEqual(TEXT("402 button"), R.ActionLabel, FString(TEXT("Open OpenAI billing")));
	}
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(Url, 429, TEXT("{}"));
		const FKismetAIProviderCheckResult R = Check(TEXT("openai"), TEXT("gpt-6.1-sol"), Fetcher);
		TestTrue(TEXT("429 is rate limited"), R.Status == EKismetAIProviderCheckStatus::RateLimited);
		TestFalse(TEXT("a rate limit never refuses the run"), R.Blocks());
		TestEqual(TEXT("429 code"), R.Code(), FString(TEXT("provider_rate_limited")));
		TestTrue(TEXT("429 message suggests waiting or another model"), R.Message.Contains(TEXT("wait a minute or pick another model")));
	}
	for (const int32 Flaky : { 0, 404, 500, 502, 503 })
	{
		FFixtureHttpFetcher Fetcher;
		if (Flaky != 0) Fetcher.On(Url, Flaky, TEXT("upstream error"));
		const FKismetAIProviderCheckResult R = Check(TEXT("openai"), TEXT("gpt-6.1-sol"), Fetcher);
		TestTrue(FString::Printf(TEXT("HTTP %d from a cloud list is unchecked"), Flaky), R.Status == EKismetAIProviderCheckStatus::Unchecked);
		TestFalse(FString::Printf(TEXT("HTTP %d lets the run proceed"), Flaky), R.Blocks());
		TestTrue(FString::Printf(TEXT("HTTP %d has no code"), Flaky), R.Code().IsEmpty());
	}
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(Url, 200, TEXT("<html>not json</html>"));
		TestFalse(TEXT("an unreadable list lets the run proceed"), Check(TEXT("openai"), TEXT("gpt-6.1-sol"), Fetcher).Blocks());
	}
	{
		// No key: the no-key gate answers first; the check sends nothing.
		FFixtureHttpFetcher Fetcher;
		FKismetAIAgentConfig NoKey;
		NoKey.ProviderId = TEXT("openai");
		NoKey.Model = TEXT("gpt-6.1-sol");
		NoKey.ProviderKeys.Reset();
		if (!KismetAIProviders::HasUsableKey(NoKey, CheckedProfile(TEXT("openai"))))
		{
			const FKismetAIProviderCheckResult R = KismetAIProviderCheck::Run(NoKey, CheckedProfile(TEXT("openai")), Fetcher);
			TestTrue(TEXT("no key: unchecked"), R.Status == EKismetAIProviderCheckStatus::Unchecked);
			TestEqual(TEXT("no key: no request"), Fetcher.Requests.Num(), 0);
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FProviderCheck_ModelListed,
	"KismetAI.ProviderCheck.ModelListed", KismetAIProviderCheckTest::Flags)
bool FProviderCheck_ModelListed::RunTest(const FString& Parameters)
{
	using namespace KismetAIProviderCheckTest;
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(TEXT("https://api.openai.com/v1/models"), 200, OpenAIList);
		TestTrue(TEXT("a listed model passes"), Check(TEXT("openai"), TEXT("gpt-6.1-sol"), Fetcher).Status == EKismetAIProviderCheckStatus::Ok);
		const FKismetAIProviderCheckResult R = Check(TEXT("openai"), TEXT("gpt-argon-9"), Fetcher);
		TestTrue(TEXT("an unlisted model is not available"), R.Status == EKismetAIProviderCheckStatus::ModelNotFound);
		TestTrue(TEXT("an unlisted model refuses the run"), R.Blocks());
		TestEqual(TEXT("model code"), R.Code(), FString(TEXT("model_unavailable")));
		TestEqual(TEXT("model message"), R.Message, FString(TEXT("Model gpt-argon-9 isn't available on OpenAI. Pick another model.")));
		TestTrue(TEXT("offers listed models"), R.AvailableModels.Contains(TEXT("gpt-6.1-sol")) && R.AvailableModels.Contains(TEXT("gpt-6.2-astra")));
		TestTrue(TEXT("at most five suggestions"), R.AvailableModels.Num() <= 5);
	}
	{
		// Anthropic lists dated snapshots; the alias resolves to one of them.
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(TEXT("https://api.anthropic.com/v1/models?limit=1000"), 200, AnthropicModelsBody);
		TestFalse(TEXT("an alias of a listed snapshot passes"), Check(TEXT("anthropic"), TEXT("claude-opus-5-5"), Fetcher).Blocks());
	}
	{
		// An empty cloud list says nothing about the model.
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(TEXT("https://api.openai.com/v1/models"), 200, TEXT(R"({"object":"list","data":[]})"));
		TestFalse(TEXT("an empty cloud list does not refuse"), Check(TEXT("openai"), TEXT("gpt-argon-9"), Fetcher).Blocks());
	}
	{
		// A plan's list is not trusted to name every model it serves.
		const FKismetAIProviderProfile& Plan = CheckedProfile(TEXT("zai-coding"));
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(KismetAIModelsApi::ExpandUrl(Plan.ModelsUrl, Plan.BaseUrl), 200, TEXT(R"({"data":[{"id":"glm-5.3"}]})"));
		TestFalse(TEXT("a plan's list does not refuse a model"), Check(TEXT("zai-coding"), TEXT("glm-9-unknown"), Fetcher).Blocks());
	}

	TArray<FKismetAILiveModel> Live;
	for (const TCHAR* Id : { TEXT("qwen3:latest"), TEXT("deepseek/deepseek-v4"), TEXT("claude-opus-5-5-20261101") })
	{
		FKismetAILiveModel M;
		M.Id = Id;
		Live.Add(M);
	}
	TestTrue(TEXT("Ollama: a bare name is :latest"), KismetAIProviderCheck::IsListed(Live, TEXT("qwen3"), CheckedProfile(TEXT("ollama"))));
	TestFalse(TEXT("Ollama: another tag is not pulled"), KismetAIProviderCheck::IsListed(Live, TEXT("qwen3:32b"), CheckedProfile(TEXT("ollama"))));
	TestTrue(TEXT("OpenRouter: a :free variant of a listed id"), KismetAIProviderCheck::IsListed(Live, TEXT("deepseek/deepseek-v4:free"), CheckedProfile(TEXT("openrouter"))));
	TestTrue(TEXT("case-insensitive"), KismetAIProviderCheck::IsListed(Live, TEXT("DeepSeek/DeepSeek-V4"), CheckedProfile(TEXT("openrouter"))));
	TestFalse(TEXT("a prefix that is not a dated snapshot does not match"), KismetAIProviderCheck::IsListed(Live, TEXT("claude-opus"), CheckedProfile(TEXT("anthropic"))));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FProviderCheck_LocalServers,
	"KismetAI.ProviderCheck.LocalServers", KismetAIProviderCheckTest::Flags)
bool FProviderCheck_LocalServers::RunTest(const FString& Parameters)
{
	using namespace KismetAIProviderCheckTest;
	const FString Tags = TEXT("http://localhost:11434/api/tags");
	{
		FFixtureHttpFetcher Fetcher;  // nothing answers
		const FKismetAIProviderCheckResult R = Check(TEXT("ollama"), TEXT("qwen3"), Fetcher);
		TestTrue(TEXT("Ollama not answering is down"), R.Status == EKismetAIProviderCheckStatus::ServerDown);
		TestTrue(TEXT("a down server refuses the run"), R.Blocks());
		TestEqual(TEXT("down code"), R.Code(), FString(TEXT("local_server_down")));
		TestTrue(TEXT("says how to start Ollama"), R.Message.Contains(TEXT("ollama serve")));
	}
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(Tags, 200, OllamaList);
		TestTrue(TEXT("a pulled model passes"), Check(TEXT("ollama"), TEXT("qwen3"), Fetcher).Status == EKismetAIProviderCheckStatus::Ok);
		const FKismetAIProviderCheckResult R = Check(TEXT("ollama"), TEXT("llama3.1:8b"), Fetcher);
		TestEqual(TEXT("a model not pulled is unavailable"), R.Code(), FString(TEXT("model_unavailable")));
		TestEqual(TEXT("pull message"), R.Message,
			FString(TEXT("Model llama3.1:8b isn't pulled in Ollama. Run `ollama pull llama3.1:8b`, or pick an installed model.")));
		TestTrue(TEXT("offers installed models"), R.AvailableModels.Contains(TEXT("qwen3:latest")));
	}
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(Tags, 200, TEXT(R"({"models":[]})"));
		TestEqual(TEXT("nothing pulled: the model is unavailable"), Check(TEXT("ollama"), TEXT("qwen3"), Fetcher).Code(), FString(TEXT("model_unavailable")));
	}
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(Tags, 500, TEXT("boom"));
		TestFalse(TEXT("a local 500 says the server is up; the run proceeds"), Check(TEXT("ollama"), TEXT("qwen3"), Fetcher).Blocks());
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FProviderCheck_Balance,
	"KismetAI.ProviderCheck.Balance", KismetAIProviderCheckTest::Flags)
bool FProviderCheck_Balance::RunTest(const FString& Parameters)
{
	using namespace KismetAIProviderCheckTest;
	const FString DeepSeekModels = TEXT("https://api.deepseek.com/models");
	const FString DeepSeekBalance = TEXT("https://api.deepseek.com/user/balance");
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(DeepSeekModels, 200, DeepSeekList);
		Fetcher.On(DeepSeekBalance, 200, TEXT(R"({"is_available":false,"balance_infos":[{"currency":"USD","total_balance":"0.00"}]})"));
		const FKismetAIProviderCheckResult R = Check(TEXT("deepseek"), TEXT("deepseek-chat"), Fetcher);
		TestEqual(TEXT("DeepSeek is_available=false is no credit"), R.Code(), FString(TEXT("provider_no_credit")));
		TestEqual(TEXT("DeepSeek billing page"), R.ActionUrl, FString(TEXT("https://platform.deepseek.com/top_up")));
		TestEqual(TEXT("list then balance"), Fetcher.Requests.Num(), 2);
	}
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(DeepSeekModels, 200, DeepSeekList);
		Fetcher.On(DeepSeekBalance, 200, TEXT(R"({"is_available":true,"balance_infos":[{"currency":"USD","total_balance":"4.20"}]})"));
		TestTrue(TEXT("DeepSeek with balance passes"), Check(TEXT("deepseek"), TEXT("deepseek-chat"), Fetcher).Status == EKismetAIProviderCheckStatus::Ok);
	}
	{
		FFixtureHttpFetcher Fetcher;
		Fetcher.On(DeepSeekModels, 200, DeepSeekList);  // balance does not answer
		TestFalse(TEXT("a balance endpoint that does not answer lets the run proceed"), Check(TEXT("deepseek"), TEXT("deepseek-chat"), Fetcher).Blocks());
	}

	TestTrue(TEXT("Moonshot available_balance 0 is empty"), KismetAIProviderCheck::BalanceSaysEmpty(TEXT("moonshot"),
		TEXT(R"({"code":0,"data":{"available_balance":0,"voucher_balance":0,"cash_balance":-1.5},"status":true})"), TEXT("kimi-k3.1-pro")));
	TestFalse(TEXT("Moonshot positive balance"), KismetAIProviderCheck::BalanceSaysEmpty(TEXT("moonshot"),
		TEXT(R"({"code":0,"data":{"available_balance":49.58,"voucher_balance":46.58,"cash_balance":3.0},"status":true})"), TEXT("kimi-k3.1-pro")));
	TestTrue(TEXT("OpenRouter key limit used up"), KismetAIProviderCheck::BalanceSaysEmpty(TEXT("openrouter_key"),
		TEXT(R"({"data":{"limit":5,"limit_remaining":0,"usage":5,"is_free_tier":false}})"), TEXT("anthropic/claude-opus-5-5")));
	TestFalse(TEXT("OpenRouter :free models still run"), KismetAIProviderCheck::BalanceSaysEmpty(TEXT("openrouter_key"),
		TEXT(R"({"data":{"limit":5,"limit_remaining":0}})"), TEXT("deepseek/deepseek-v4:free")));
	TestFalse(TEXT("OpenRouter key without a limit"), KismetAIProviderCheck::BalanceSaysEmpty(TEXT("openrouter_key"),
		TEXT(R"({"data":{"limit":null,"limit_remaining":null,"usage":12}})"), TEXT("anthropic/claude-opus-5-5")));
	TestFalse(TEXT("an unreadable body is not empty"), KismetAIProviderCheck::BalanceSaysEmpty(TEXT("deepseek"), TEXT("oops"), TEXT("deepseek-chat")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FProviderCheck_CacheAndTelemetry,
	"KismetAI.ProviderCheck.CacheAndTelemetry", KismetAIProviderCheckTest::Flags)
bool FProviderCheck_CacheAndTelemetry::RunTest(const FString& Parameters)
{
	using namespace KismetAIProviderCheckTest;
	TSharedRef<FFixtureHttpFetcher> Fetcher = MakeShared<FFixtureHttpFetcher>();
	Fetcher->On(TEXT("https://api.openai.com/v1/models"), 401, TEXT("{}"));
	FKismetAIProviderCheckCache Cache(Fetcher);
	const FKismetAIAgentConfig Config = ConfigFor(TEXT("openai"), TEXT("gpt-6.1-sol"));
	TestFalse(TEXT("nothing cached at first"), Cache.Lookup(Config).IsSet());
	Cache.CheckNow(Config);
	const TOptional<FKismetAIProviderCheckResult> Cached = Cache.Lookup(Config);
	TestTrue(TEXT("a check is cached"), Cached.IsSet() && Cached->Code() == TEXT("provider_key_rejected"));

	FKismetAIAgentConfig NewKey = Config;
	KismetAIProviders::SetApiKey(NewKey, CheckedProfile(TEXT("openai")).KeySlot, TEXT("sk-another-key"));
	TestFalse(TEXT("a new key is a new cache entry"), Cache.Lookup(NewKey).IsSet());
	FKismetAIAgentConfig NewModel = Config;
	NewModel.Model = TEXT("gpt-6.2-astra");
	TestFalse(TEXT("a new model is a new cache entry"), Cache.Lookup(NewModel).IsSet());
	TestFalse(TEXT("the cache key never holds the key"),
		KismetAIProviderCheck::CacheKey(Config, CheckedProfile(TEXT("openai"))).Contains(TEXT("sk-test-key")));
	Cache.Reset();
	TestFalse(TEXT("reset clears"), Cache.Lookup(Config).IsSet());

	TestTrue(TEXT("refusals are re-checked sooner than passes"),
		FKismetAIProviderCheckCache::TtlFor(EKismetAIProviderCheckStatus::KeyRejected) < FKismetAIProviderCheckCache::TtlFor(EKismetAIProviderCheckStatus::Ok));
	TestTrue(TEXT("an unfinished check is retried soonest"),
		FKismetAIProviderCheckCache::TtlFor(EKismetAIProviderCheckStatus::Unchecked) <= FKismetAIProviderCheckCache::TtlFor(EKismetAIProviderCheckStatus::RateLimited));

	// Every code survives the telemetry projection as run_blocked's failure_code.
	for (const FString& Code : KismetAIProviderCheck::Codes())
	{
		TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("failure_code"), Code);
		FString Kept;
		KismetAIDiagnostics::SafeProjection(Payload)->TryGetStringField(TEXT("failure_code"), Kept);
		TestEqual(FString::Printf(TEXT("%s is allowlisted"), *Code), Kept, Code);
	}
	// A message is free text and never a label.
	TestFalse(TEXT("free text is not allowlisted"), KismetAIDiagnostics::AllowsLabel(TEXT("failure_code"), TEXT("OpenAI rejected the API key")));
	return true;
}
