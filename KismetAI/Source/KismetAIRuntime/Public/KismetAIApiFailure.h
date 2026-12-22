// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"

struct FModelCallOutcome;
enum class EKismetAIWireProtocol : uint8;

// Why a model call failed, in a fixed vocabulary that telemetry may carry.
//
// The provider's own error text is free text that can echo the request, so the
// api_error event never sends it. It sends a stage and a reason from the lists
// below instead. A reason is only given when the evidence names it: curl's exit
// code, the provider's error type or code, or the provider's message about the
// model. A numeric code inside the provider's error body counts as its error code.
// An HTTP status alone never picks a reason; without evidence the reason is
// "unknown" and the status is reported next to it.
namespace KismetAIApiFailure
{
	// Stages: where the call stopped.
	//   pre_request          refused on this machine; nothing was sent
	//   connect              no connection to the provider (DNS, TCP, TLS, connect timeout)
	//   awaiting_response    connected, but no HTTP status arrived
	//   http_response        the provider answered with a non-200 status
	//   stream               HTTP 200, then an error inside the stream or a cut stream
	//   response_validation  a complete 200 response the agent could not use
	//   unknown              the evidence does not say
	inline const TCHAR* const StagePreRequest = TEXT("pre_request");
	inline const TCHAR* const StageConnect = TEXT("connect");
	inline const TCHAR* const StageAwaitingResponse = TEXT("awaiting_response");
	inline const TCHAR* const StageHttpResponse = TEXT("http_response");
	inline const TCHAR* const StageStream = TEXT("stream");
	inline const TCHAR* const StageResponseValidation = TEXT("response_validation");
	inline const TCHAR* const Unknown = TEXT("unknown");

	// Every stage and reason value. SafeProjection admits exactly these.
	KISMETAIRUNTIME_API const TSet<FString>& Stages();
	KISMETAIRUNTIME_API const TSet<FString>& Reasons();

	// Reason from the provider's error type or code and its message.
	KISMETAIRUNTIME_API FString ReasonForError(const FString& ErrorType, const FString& ErrorMessage);

	// Reason from curl's exit code; empty when the code names no network failure.
	KISMETAIRUNTIME_API FString ReasonForCurlExit(int32 ExitCode);

	// Stage of one transport attempt. ConnectSeconds is curl's time_connect:
	// zero when no connection was made, negative when unknown.
	KISMETAIRUNTIME_API FString StageForAttempt(bool bExecOk, int32 ExitCode, int32 ResponseCode,
		double ConnectSeconds);

	// Stage and reason of one classified transport attempt.
	KISMETAIRUNTIME_API void MarkAttempt(FModelCallOutcome& Outcome, bool bExecOk, int32 ExitCode,
		int32 ResponseCode, double ConnectSeconds);

	// Stage given by the caller, reason from the outcome's error type and message.
	KISMETAIRUNTIME_API void Mark(FModelCallOutcome& Outcome, const TCHAR* Stage);

	// The outcome's reason from Reasons(): its marked reason, else one derived
	// from its error type and message. Never empty.
	KISMETAIRUNTIME_API FString ReasonForOutcome(const FModelCallOutcome& Outcome);

	// curl exit codes for a TLS failure: handshake, certificate or key.
	KISMETAIRUNTIME_API bool IsTlsExit(int32 ExitCode);

	// What the user reads when curl failed: names the kind of network failure
	// and whether the provider had started answering (ResponseCode 200).
	KISMETAIRUNTIME_API FString TransportMessage(int32 ExitCode, int32 ResponseCode);

	// The same for a local or custom server that accepted the request and then
	// ran into a time limit: the model was slow, the connection was fine.
	KISMETAIRUNTIME_API FString LocalTimeoutMessage(int32 ResponseCode, int32 IdleSeconds, int32 CeilingSeconds);

	// How many retries a failed attempt gets. A failure that repeats exactly
	// (a TLS interception, a stream this client cannot read, an error the
	// provider sends inside a 200 stream) burned six requests in about twenty
	// seconds and still failed; those get one retry. Transient provider
	// conditions (rate limit, overload, internal error) keep ConfiguredMax.
	KISMETAIRUNTIME_API int32 MaxRetriesFor(const FModelCallOutcome& Outcome, int32 ConfiguredMax);

	// "anthropic_messages", "openai_responses" or "openai_chat".
	KISMETAIRUNTIME_API FString ApiTypeName(EKismetAIWireProtocol Protocol);
	KISMETAIRUNTIME_API const TSet<FString>& ApiTypes();
}
