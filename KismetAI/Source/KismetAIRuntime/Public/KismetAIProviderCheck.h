// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "KismetAIModelDiscovery.h"
#include "HAL/CriticalSection.h"
#include "Templates/Function.h"

struct FKismetAIAgentConfig;
struct FKismetAIProviderProfile;
class FJsonObject;

// Pre-run provider check: does the selected profile accept the key, does it
// list the model, is there credit left, is the local server up?
//
// Most setup failures (a rejected key, an empty account, a model id the
// provider does not serve, Ollama not started) used to surface only as the
// first model request's error. The check finds them with free requests only:
// the profile's model list (models_url) and, where the provider publishes one,
// its balance endpoint (balance_url). It never sends a completion request;
// KismetAIConnectionTest does, once, when a provider is connected.
//
// The check runs on the thread pool and its result is cached for a short time
// per profile, base URL, key and model. A launch reads the cache and never
// waits: no result yet, a timeout, a 5xx or an unparsable body all let the run
// proceed (Unchecked). Only a definite answer (401/403, 402 or a zero balance,
// a list that does not name the model, a local server that does not answer)
// refuses a run. A 429 is reported as a warning and never refuses.

enum class EKismetAIProviderCheckStatus : uint8
{
	Ok,             // the provider answered and nothing is wrong
	Unchecked,      // nothing to check, or the check could not finish: the run proceeds
	KeyRejected,    // 401/403 from the list or balance endpoint
	NoCredit,       // 402, or the balance endpoint reports nothing to spend
	ModelNotFound,  // the list does not name the model (or the local runtime has not pulled it)
	ServerDown,     // a local or custom server did not answer
	RateLimited,    // 429: a warning only
	// Only KismetAIConnectionTest finds these two.
	ToolsUnsupported, // the model or server refuses tool calls, which every edit needs
	TestFailed,     // the test request failed for another reason: a warning only
};

struct KISMETAIRUNTIME_API FKismetAIProviderCheckResult
{
	EKismetAIProviderCheckStatus Status = EKismetAIProviderCheckStatus::Unchecked;
	FString ProviderId;
	FString ProviderName;
	FString Model;
	int32 HttpStatus = 0;           // the answer that decided the status; 0 = none
	FString Message;                // one sentence for the user, with one next step
	FString ActionUrl;              // billing or key page, when there is one
	FString ActionLabel;            // button text for ActionUrl
	TArray<FString> AvailableModels;// ModelNotFound: a few ids the provider does list

	// True for the statuses that refuse a run.
	bool Blocks() const;

	// Closed code for the panel, REST and run_blocked: provider_key_rejected,
	// provider_no_credit, model_unavailable, local_server_down,
	// provider_rate_limited, model_tools_unsupported, connection_test_failed.
	// Empty for Ok and Unchecked.
	FString Code() const;

	// {code, error_code, message, provider, model, http_status, action_url,
	// action_label, suggestions} for the panel's error card and REST error data.
	TSharedRef<FJsonObject> ToJson() const;
};

namespace KismetAIProviderCheck
{
	// Every code Code() can return. KismetAIDiagnostics allowlists these.
	KISMETAIRUNTIME_API const TArray<FString>& Codes();

	// Blocking: list (and balance) requests through Fetcher. Call off the game
	// thread. Profiles without a usable key are Unchecked: the no-key gate
	// answers those before this check is consulted.
	KISMETAIRUNTIME_API FKismetAIProviderCheckResult Run(const FKismetAIAgentConfig& Config,
		const FKismetAIProviderProfile& Profile, IKismetAIHttpFetcher& Fetcher);

	// A result for Config's selection with the status's message and link filled
	// in. Message replaces the standard wording; TestFailed has none of its own.
	KISMETAIRUNTIME_API FKismetAIProviderCheckResult MakeResult(const FKismetAIAgentConfig& Config,
		const FKismetAIProviderProfile& Profile, EKismetAIProviderCheckStatus Status, int32 HttpStatus, const FString& Message = FString());

	// The status a list or balance response means. Body only tells a bad key from
	// another refusal where the provider answers both with HTTP 400 (Google).
	// 2xx = Ok; no answer = ServerDown for a self-hosted profile, else Unchecked.
	KISMETAIRUNTIME_API EKismetAIProviderCheckStatus ClassifyStatus(int32 HttpStatus, bool bSelfHosted, const FString& Body = FString());

	// Whether Live names WireModel: exact (case-insensitive), a dated snapshot
	// of it (claude-x-5 / claude-x-5-20261101), Ollama's implicit ":latest", or
	// an OpenRouter variant suffix (":free") of a listed id.
	KISMETAIRUNTIME_API bool IsListed(const TArray<FKismetAILiveModel>& Live, const FString& WireModel, const FKismetAIProviderProfile& Profile);

	// Balance body per balance_format ("deepseek", "moonshot", "openrouter_key").
	// True when the body says the account cannot spend. False on anything else,
	// including a body it cannot read.
	KISMETAIRUNTIME_API bool BalanceSaysEmpty(const FString& Format, const FString& Body, const FString& WireModel);

	// Cache key: profile, base URL, model and a hash of the key. The key itself
	// is never stored.
	KISMETAIRUNTIME_API FString CacheKey(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile);
}

class KISMETAIRUNTIME_API FKismetAIProviderCheckCache
{
public:
	explicit FKismetAIProviderCheckCache(TSharedRef<IKismetAIHttpFetcher> InFetcher);

	// The curl fetcher, shared by the panel and REST launch paths.
	static FKismetAIProviderCheckCache& Get();

	static constexpr double OkTtlSeconds = 600.0;
	static constexpr double BlockedTtlSeconds = 120.0;
	static constexpr double WarningTtlSeconds = 60.0;
	static constexpr double UncheckedTtlSeconds = 30.0;

	// The result for Config's current selection while it is fresh. Never blocks.
	TOptional<FKismetAIProviderCheckResult> Lookup(const FKismetAIAgentConfig& Config) const;

	// Start a check on the thread pool unless a fresh result exists (and
	// bForce is false) or one is already running for the same key. OnDone runs
	// on the game thread with the stored result.
	void RequestAsync(const FKismetAIAgentConfig& Config, bool bForce = false,
		TFunction<void(const FKismetAIProviderCheckResult&)> OnDone = nullptr);

	// Blocking check that stores its result, unless a newer answer (a live test's)
	// was stored while it ran. Call off the game thread (tests
	// call it directly with a fake fetcher).
	FKismetAIProviderCheckResult CheckNow(const FKismetAIAgentConfig& Config);

	void Store(const FString& Key, const FKismetAIProviderCheckResult& Result);
	void Reset();

	static double TtlFor(EKismetAIProviderCheckStatus Status);

private:
	struct FEntry
	{
		FKismetAIProviderCheckResult Result;
		double ExpiresAt = 0.0;
		double StoredAt = 0.0;
	};

	TSharedRef<IKismetAIHttpFetcher> Fetcher;
	mutable FCriticalSection Lock;
	TMap<FString, FEntry> Entries;
	TSet<FString> InFlight;
};
