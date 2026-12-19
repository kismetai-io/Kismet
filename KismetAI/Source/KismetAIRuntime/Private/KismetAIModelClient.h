// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"
#include "HAL/PlatformProcess.h"
#include "HAL/ThreadSafeBool.h"
#include "KismetAIAgent.h"
#include "KismetAIModelClientInterface.h"
#include "KismetAISSEParser.h"

class ILLMProvider;
class ILLMStreamState;

// Incremental decode of one attempt's response bytes: SSE framing, the
// provider's stream state and the text/thinking callbacks. Bytes may arrive in
// any chunking (curl's file grows by whatever the socket delivered).
class FKismetAIStreamDecoder
{
public:
	FKismetAIStreamDecoder(ILLMStreamState& InState, const FModelCallbacks& InCallbacks);

	// Feed newly arrived bytes; complete events are dispatched immediately.
	void Feed(const uint8* Bytes, int64 Length);

	// End of the byte stream: dispatch a final event that has no trailing
	// newline or no closing blank line. Never dispatches a partial line as
	// anything but what it parses to.
	void Finish();

private:
	void DispatchPending();
	static bool CarriesModelOutput(const FKismetAISSEEvent& Event);

	ILLMStreamState& State;
	const FModelCallbacks& Callbacks;
	FKismetAISSEParser Parser;
	bool bLastByteWasNewline = true;
	bool bAnyBytes = false;
	bool bOutputReported = false;
};

// Production client: curl subprocess + the provider's SSE stream state.
class FKismetAICurlModelClient final : public IKismetAIModelClient
{
public:
	explicit FKismetAICurlModelClient(const FString& ModelId);
	explicit FKismetAICurlModelClient(const FKismetAIAgentConfig& Config);
	virtual ~FKismetAICurlModelClient() override;

	virtual FModelCallOutcome Call(const FModelCallRequest& Request, const FModelCallbacks& Callbacks) override;
	virtual FModelCallOutcome CallWithRetry(const FModelCallRequest& Request, const FModelCallbacks& Callbacks) override;
	virtual void Cancel() override;
	virtual FString GetProviderName() const override;
	virtual int32 RefreshLoadedContext(const FKismetAIAgentConfig& Config, bool bRunStart) override;
	virtual FString GetProviderProfileId() const override { return ProviderProfileId; }
	virtual FString GetApiType() const override;
	virtual int32 CacheTtlSeconds() const override;

	// --- curl invocation (pure, exposed for testability) ---
	// Credentials must never reach the curl command line: argv is world-readable
	// through `ps` for the lifetime of the call.
	static FString BuildCurlConfigFile(const TArray<FString>& Headers);
	static constexpr int32 ConnectTimeoutSeconds = 10;
	// Seconds with no bytes from the provider (before the first byte or
	// mid-stream) before the call is abandoned. Local servers get longer, from
	// Config.LocalIdleTimeoutSeconds: they send nothing while they read the
	// prompt, which can take many minutes on a slow machine.
	static constexpr int32 CloudIdleTimeoutSeconds = 300;
	// Ceiling for one call that keeps streaming. A local call gets this on top
	// of its idle limit, so a long wait never uses up the time to answer.
	static constexpr int32 MaxCallSeconds = 3600;
	static int32 IdleTimeoutFor(const FKismetAIAgentConfig& Config);
	static int32 MaxCallSecondsFor(const FKismetAIAgentConfig& Config);
	static FString BuildCurlArgs(const FString& Url, const FString& ConfigPath,
		const FString& BodyPath, const FString& OutputPath, int32 IdleTimeoutSeconds = CloudIdleTimeoutSeconds,
		int32 CeilingSeconds = MaxCallSeconds);
	static FString MakeCallScratchDir();
	// Status and time_connect from curl's -w output ("<http_code> <time_connect>").
	// The pipe also carries stderr, so an error line may come first: only the last
	// two tokens count. OutConnectSeconds is -1 when absent; OutResponseCode 0.
	static void ParseWriteOut(const FString& StdOut, int32& OutResponseCode, double& OutConnectSeconds);
	// The retry-after header as seconds, from the same output. -1 when the server
	// sent none, sent a date, or curl is older than 7.83 and cannot print headers.
	// Capped at MaxRetryAfterSeconds: a longer wait looks like a hang.
	static constexpr double MaxRetryAfterSeconds = 120.0;
	static double ParseRetryAfter(const FString& StdOut);
	// An error response body as a JSON object. Google's OpenAI-compatible endpoint
	// wraps it in an array ([{"error":{...}}]): the first object element is used.
	// Null when the body is neither.
	static TSharedPtr<FJsonObject> ParseErrorJson(const FString& Body);

	// --- post-transport classification and retry (pure, exposed for tests) ---
	//
	// Everything Call does after the transport finished: turn the provider's
	// decoded stream state, the raw body, curl's exit code and the HTTP status
	// into an outcome. Partial tool calls never become a Success here.
	// LocalIdleTimeoutSeconds is the limit a self-hosted call ran with, 0 for a
	// cloud call: it decides what a timeout tells the user.
	static FModelCallOutcome ClassifyAttempt(const ILLMProvider& Provider, const ILLMStreamState& State,
		const FString& RawOutput, int32 ExitCode, int32 ResponseCode, bool bExecOk, bool bCancelled,
		double ConnectSeconds = -1.0, int32 LocalIdleTimeoutSeconds = 0);

	// The retry policy CallWithRetry runs, with the single attempt and the
	// cancellation flag supplied by the caller. CallWithRetry is exactly
	// RunRetryLoop(Request, Callbacks, Call, bCancelled).
	static FModelCallOutcome RunRetryLoop(const FModelCallRequest& Request, const FModelCallbacks& Callbacks,
		TFunctionRef<FModelCallOutcome(const FModelCallRequest&)> CallOnce, TFunctionRef<bool()> IsCancelled);

private:
	TUniquePtr<ILLMProvider> Provider;
	FString ProviderProfileId;  // profile Provider was built for
	FString LastPreflightKey;   // local profile|base URL|model that passed PreflightLocal

	// Set by Cancel(); observed by the curl wait loop and the retry backoff.
	FThreadSafeBool bCancelled = false;

	// In-flight curl subprocess, terminated by Cancel().
	FCriticalSection CurlProcMutex;
	FProcHandle ActiveCurlProc;
};
