// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "KismetAIProviderCheck.h"
#include "Templates/Function.h"

struct FKismetAIAgentConfig;
class IKismetAIModelClient;

// Live connection test: one real, tiny conversation with the selected model.
//
// KismetAIProviderCheck uses free requests, so it cannot see an empty Anthropic
// or OpenAI account, a model that cannot call tools, or a provider that refuses
// the turn after a tool call. This test sends what a run sends, in the same
// request shape: a prompt with one tool, then the tool's result. The user pays
// for it (usually less than a cent), so it runs only when a provider is
// connected or the user asks, never before a run.
//
// A definite failure is stored in FKismetAIProviderCheckCache, so the launch
// gate and the panel show the same message. The next free check replaces it,
// which is how a top-up or a new key is noticed.
namespace KismetAIConnectionTest
{
	// Whole test, both requests. A local server may first load the model.
	inline constexpr float CloudTimeoutSeconds = 60.f;
	inline constexpr float SelfHostedTimeoutSeconds = 180.f;

	inline const TCHAR* const ToolName = TEXT("connection_check");

	// Blocking: at most two requests through Client, without retries. Call off
	// the game thread. A cancelled client reads as "did not answer in time".
	KISMETAIRUNTIME_API FKismetAIProviderCheckResult Run(const FKismetAIAgentConfig& Config, IKismetAIModelClient& Client,
		TFunctionRef<bool()> IsTimedOut);

	// The free check, then (unless that already refuses the selection) the live
	// test, on a thread of its own. The result is stored in the check cache and
	// passed to OnDone on the game thread. False when a test of the same
	// provider, model and key is already running: OnDone is then never called.
	KISMETAIRUNTIME_API bool RunAsync(const FKismetAIAgentConfig& Config,
		TFunction<void(const FKismetAIProviderCheckResult&)> OnDone);

	// Cancels running tests and waits for their threads. Module shutdown.
	KISMETAIRUNTIME_API void Shutdown();
}
