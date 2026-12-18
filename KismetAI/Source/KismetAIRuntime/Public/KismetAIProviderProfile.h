// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "KismetAISignIn.h"

#include "CoreMinimal.h"

struct FKismetAIAgentConfig;

// Provider profiles: where a request goes and how it authenticates, loaded from
// Config/providers.json.
//
// Routing used to be decided by the model id's prefix (IsOpenAIModel /
// IsMinimaxModel), which cannot express a model served by two
// hosts (DeepSeek direct vs OpenRouter), a local runtime, or an id with no
// recognisable prefix. A run now resolves a profile — explicitly chosen, or the
// catalog's provider for the model — and the profile names the wire protocol,
// base URL and key slot. There is no fallback to another profile's key.

enum class EKismetAIWireProtocol : uint8
{
	AnthropicMessages,  // POST {base}/v1/messages, Anthropic SSE
	OpenAIResponses,    // POST {base}/v1/responses, Responses SSE
	OpenAIChat,         // POST {base}/chat/completions, Chat Completions SSE
};

enum class EKismetAIAuthStyle : uint8
{
	None,             // local runtimes
	XApiKey,          // x-api-key: <key>
	Bearer,           // Authorization: Bearer <key>
	XApiKeyAndBearer, // both — third-party Anthropic-compatible hosts disagree on which they read
};

// One model a plan profile offers ("models" in providers.json).
struct FKismetAIProfileModel
{
	FString Id;
	FString Name;
	int32 ContextWindow = 0;   // 0 = not stated
};

struct KISMETAIRUNTIME_API FKismetAIProviderProfile
{
	FString Id;
	FString DisplayName;
	// Where the user connects providers, profiles that share a Vendor are one
	// row and Option names each within it ("API key", "Coding Plan, China").
	// Vendor defaults to DisplayName.
	FString Vendor;
	FString Option;
	EKismetAIWireProtocol Protocol = EKismetAIWireProtocol::AnthropicMessages;
	FString BaseUrl;            // default; may be empty for custom profiles
	FString BaseUrlEnvVar;      // optional override from the environment
	FString KeySlot;            // keystore slot; empty = no key (local)
	FString KeyEnvVar;          // optional key from the environment
	EKismetAIAuthStyle Auth = EKismetAIAuthStyle::XApiKey;
	TMap<FString, FString> ExtraHeaders;
	bool bPromptCacheMarkers = false;   // Anthropic cache_control breakpoints
	bool bSystemAsString = false;       // send "system" as a string (some compat hosts)
	bool bLocal = false;                // runs on this machine; no key required
	bool bCustomModels = false;         // the user types any model id
	FString StripModelSuffix;           // removed from the wire model id
	FString KeyUrl;                     // where the user gets a key
	bool bPlan = false;                 // a subscription plan's own key or sign-in, not pay-per-use
	FString PlanNotice;                 // the plan's usage limits, shown where the user connects it
	// Plan profiles: the models offered in the picker when the plan has no list
	// endpoint, or before its list has been read.
	TArray<FKismetAIProfileModel> Models;
	// Account sign-in (KismetAISignIn). While signed in, the sign-in's access
	// token is this profile's credential; a profile may also take a key.
	EKismetAISignInFlow SignIn = EKismetAISignInFlow::None;
	FString ResponsesPath;              // openai_responses only: path after the base URL; empty = /v1/responses
	bool bPromptCacheKey = false;       // openai_responses only: send prompt_cache_key, one key per session
	bool bSystemPromptAsMessage = false; // openai_responses only: send the system prompt as the first input message
	bool bResponsesStateless = false;   // openai_responses only: send store:false and ask for encrypted reasoning

	// Model list endpoint (KismetAIModelDiscovery). "{base}" and "{origin}" are
	// replaced with the resolved base URL and its scheme://host[:port]. Empty =
	// the provider publishes no list.
	FString ModelsUrl;
	FString ModelsFormat;               // "openrouter", "anthropic", "openai", "google", "ollama", "lmstudio"
	TMap<FString, FString> ModelsHeaders;  // sent with the list request only
	FString ModelsAuth;                 // "x-goog-api-key" = send the key in that header instead of the profile's style

	// Pre-run check (KismetAIProviderCheck). BalanceUrl is a free account
	// balance endpoint ("{base}"/"{origin}" as above), read with the list
	// headers; BalanceFormat names its body ("deepseek", "moonshot",
	// "openrouter_key"). BillingUrl is where the user adds credit.
	FString BalanceUrl;
	FString BalanceFormat;
	FString BillingUrl;
};

class KISMETAIRUNTIME_API FKismetAIProviderRegistry
{
public:
	// The shipped profiles (Config/providers.json, embedded copy first). Loaded once.
	static const FKismetAIProviderRegistry& Get();

	bool LoadFromJson(const FString& Json, FString& OutError);
	bool IsLoaded() const { return bLoaded; }

	const FKismetAIProviderProfile* Find(const FString& ProviderId) const;
	const TArray<FKismetAIProviderProfile>& GetProfiles() const { return Profiles; }

private:
	TArray<FKismetAIProviderProfile> Profiles;
	bool bLoaded = false;
};

namespace KismetAIProviders
{
	// The profile id a run uses: Config.ProviderId when set, else the catalog's
	// provider for Config.Model, else the legacy prefix rule (gpt-/o-series ->
	// openai, minimax- -> minimax, anything else -> anthropic) so
	// a saved model id that predates the catalog still goes where it always went.
	KISMETAIRUNTIME_API FString ResolveProviderId(const FKismetAIAgentConfig& Config);

	// Refuse unavailable routes before admission or transport. Anthropic has a
	// built-in profile even if providers.json could not be loaded.
	KISMETAIRUNTIME_API bool ValidateSelection(const FKismetAIAgentConfig& Config, FString& OutError,
		const FKismetAIProviderRegistry& Registry = FKismetAIProviderRegistry::Get());

	// Same, for a model id alone.
	KISMETAIRUNTIME_API FString ProviderIdForModel(const FString& Model);

	// The resolved profile. Never null: an unknown id resolves to a built-in
	// Anthropic profile and logs an error, matching the pre-profile default.
	KISMETAIRUNTIME_API const FKismetAIProviderProfile& ResolveProfile(const FKismetAIAgentConfig& Config);

	// Base URL without a trailing slash: settings override, then the profile's
	// environment variable, then the profile default. For the anthropic profile
	// a non-default Config.ApiBaseUrl is honoured too (it predates profiles).
	KISMETAIRUNTIME_API FString GetBaseUrl(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile);

	// The key for this profile's slot. The anthropic/openai/minimax slots
	// live in their historical config fields; every other slot in
	// Config.ProviderKeys. Empty when unset. Never another slot's key.
	// A signed-in profile returns its sign-in's access token instead, read
	// from FKismetAISignInStore so a renewed token reaches a running run.
	KISMETAIRUNTIME_API FString GetApiKey(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile);

	// Write a key into the config field that GetApiKey reads for Slot.
	KISMETAIRUNTIME_API void SetApiKey(FKismetAIAgentConfig& Config, const FString& Slot, const FString& Key);

	// A server the user runs or points at: a local runtime, or a custom profile
	// with no default base URL. Its models are discovered, priced 0 and health-
	// checked before a run. OpenRouter takes typed ids too but is a cloud
	// catalog, so it is not self-hosted.
	KISMETAIRUNTIME_API bool IsSelfHosted(const FKismetAIProviderProfile& Profile);

	// True when the profile needs no key or has one.
	KISMETAIRUNTIME_API bool HasUsableKey(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile);

	// Auth headers for curl (without the -H wrapper), per the profile's style.
	KISMETAIRUNTIME_API TArray<FString> BuildAuthHeaders(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile);

	// Headers for the profile's model list request: its auth (or ModelsAuth)
	// plus ModelsHeaders. Never the extra headers of the chat request.
	KISMETAIRUNTIME_API TArray<FString> BuildModelsHeaders(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile);

	// Model id as sent on the wire (StripModelSuffix applied; a model_swap fast
	// tier sends its fast model's id when Config.bFastMode is set).
	KISMETAIRUNTIME_API FString WireModelId(const FKismetAIAgentConfig& Config, const FKismetAIProviderProfile& Profile);
}
