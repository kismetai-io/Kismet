// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAIApiFailure.h"
#include "KismetAIAgent.h"
#include "KismetAIProviderProfile.h"

namespace
{
	// Errors this plugin raises itself, before or after the provider call. Their
	// error type already is the reason.
	const TSet<FString>& LocalReasons()
	{
		static const TSet<FString> Set = {
			TEXT("unsupported_provider"), TEXT("invalid_model_policy"), TEXT("transport_scratch_unavailable"),
			TEXT("local_server_unreachable"), TEXT("tools_unsupported"), TEXT("malformed_tool_arguments"),
			TEXT("incomplete_stream"), TEXT("empty_response"), TEXT("output_truncated"), TEXT("non_stream_response"),
			TEXT("context_compaction_failed"), TEXT("run_budget_exhausted"), TEXT("run_budget_unavailable")};
		return Set;
	}

	bool AnyOf(const FString& Text, std::initializer_list<const TCHAR*> Needles)
	{
		for (const TCHAR* Needle : Needles)
		{
			if (Text.Contains(Needle)) return true;
		}
		return false;
	}

	bool OneOf(const FString& Text, std::initializer_list<const TCHAR*> Values)
	{
		for (const TCHAR* Value : Values)
		{
			if (Text == Value) return true;
		}
		return false;
	}

	// The provider says the requested model does not exist or cannot be served.
	// Anthropic: not_found_error "model: x"; OpenAI: code model_not_found;
	// OpenRouter: "x is not a valid model ID"; Ollama: model "x" not found;
	// Google: "models/x is not found"; LM Studio: "No models loaded".
	bool NamesUnavailableModel(const FString& Type, const FString& Message)
	{
		if (OneOf(Type, {TEXT("model_not_found"), TEXT("model_not_available"), TEXT("unknown_model"),
			TEXT("invalid_model"), TEXT("model_not_supported")}))
		{
			return true;
		}
		if (!Message.Contains(TEXT("model"))) return false;
		if (OneOf(Type, {TEXT("not_found_error"), TEXT("not_found"), TEXT("notfounderror")})) return true;
		return AnyOf(Message, {TEXT("not found"), TEXT("does not exist"), TEXT("not a valid model"),
			TEXT("no such model"), TEXT("unknown model"), TEXT("invalid model"), TEXT("model is not available"),
			TEXT("not loaded"), TEXT("no models loaded")});
	}

	bool IsTlsExitCode(int32 ExitCode)
	{
		switch (ExitCode)
		{
		case 35: case 51: case 53: case 54: case 58: case 59: case 60:
		case 77: case 80: case 82: case 83: case 90: case 91:
			return true;
		default:
			return false;
		}
	}
}

namespace KismetAIApiFailure
{
	const TSet<FString>& Stages()
	{
		static const TSet<FString> Set = {StagePreRequest, StageConnect, StageAwaitingResponse,
			StageHttpResponse, StageStream, StageResponseValidation, Unknown};
		return Set;
	}

	const TSet<FString>& Reasons()
	{
		static const TSet<FString> Set = []()
		{
			TSet<FString> Out = LocalReasons();
			Out.Append({
				TEXT("network_timeout"), TEXT("dns_failure"), TEXT("connection_failed"), TEXT("tls_error"),
				TEXT("connection_lost"), TEXT("transport_unavailable"),
				TEXT("model_not_found"), TEXT("context_length_exceeded"), TEXT("authentication_failed"),
				TEXT("permission_denied"), TEXT("insufficient_credits"), TEXT("rate_limited"), TEXT("overloaded"),
				TEXT("provider_internal_error"), TEXT("provider_timeout"), TEXT("content_filtered"),
				TEXT("request_too_large"), TEXT("resource_not_found"), TEXT("invalid_request"),
				Unknown});
			return Out;
		}();
		return Set;
	}

	FString ReasonForError(const FString& ErrorType, const FString& ErrorMessage)
	{
		const FString Type = ErrorType.TrimStartAndEnd().ToLower();
		const FString Message = ErrorMessage.ToLower();

		if (LocalReasons().Contains(Type)) return Type;
		if (NamesUnavailableModel(Type, Message)) return TEXT("model_not_found");
		if (OneOf(Type, {TEXT("context_length_exceeded"), TEXT("prompt_too_long"), TEXT("string_above_max_length")})
			|| AnyOf(Message, {TEXT("prompt is too long"), TEXT("maximum context length"),
				TEXT("exceed context limit"), TEXT("context window"), TEXT("context length")}))
		{
			return TEXT("context_length_exceeded");
		}
		if (OneOf(Type, {TEXT("insufficient_quota"), TEXT("credit_balance_exhausted"), TEXT("billing_error"),
				TEXT("insufficient_credits"), TEXT("insufficient_balance"), TEXT("payment_required"),
				TEXT("billing_hard_limit_reached")})
			|| AnyOf(Message, {TEXT("credit balance"), TEXT("insufficient credits"), TEXT("insufficient balance"),
				TEXT("exceeded your current quota"), TEXT("no credits"), TEXT("out of credits")}))
		{
			return TEXT("insufficient_credits");
		}
		if (OneOf(Type, {TEXT("permission_error"), TEXT("permission_denied"), TEXT("forbidden"), TEXT("access_denied")}))
		{
			return TEXT("permission_denied");
		}
		// Google refuses a bad key with HTTP 400 INVALID_ARGUMENT, so only the words tell.
		if (Type.Contains(TEXT("auth")) || Type.Contains(TEXT("api_key"))
			|| AnyOf(Message, {TEXT("api key not valid"), TEXT("pass a valid api key")}))
		{
			return TEXT("authentication_failed");
		}
		if (OneOf(Type, {TEXT("rate_limit_error"), TEXT("rate_limit_exceeded"), TEXT("rate_limited"),
			TEXT("too_many_requests"), TEXT("resource_exhausted")}))
		{
			return TEXT("rate_limited");
		}
		if (OneOf(Type, {TEXT("overloaded_error"), TEXT("overloaded"), TEXT("server_overloaded"),
			TEXT("engine_overloaded"), TEXT("service_unavailable"), TEXT("unavailable")}))
		{
			return TEXT("overloaded");
		}
		if (OneOf(Type, {TEXT("api_error"), TEXT("server_error"), TEXT("internal_error"),
			TEXT("internal_server_error"), TEXT("internal")}))
		{
			return TEXT("provider_internal_error");
		}
		if (OneOf(Type, {TEXT("timeout"), TEXT("timeout_error"), TEXT("request_timeout"), TEXT("deadline_exceeded")}))
		{
			return TEXT("provider_timeout");
		}
		if (OneOf(Type, {TEXT("content_filter"), TEXT("content_policy_violation"), TEXT("content_filtered")}))
		{
			return TEXT("content_filtered");
		}
		if (OneOf(Type, {TEXT("request_too_large"), TEXT("payload_too_large")}))
		{
			return TEXT("request_too_large");
		}
		if (OneOf(Type, {TEXT("not_found_error"), TEXT("not_found")}))
		{
			return TEXT("resource_not_found");
		}
		if (OneOf(Type, {TEXT("invalid_request_error"), TEXT("invalid_request"), TEXT("bad_request"),
			TEXT("invalid_argument"), TEXT("invalid_parameter"), TEXT("invalid_value")}))
		{
			return TEXT("invalid_request");
		}
		// OpenRouter names its errors only by a numeric code in the error body:
		// {"error":{"code":402,"message"}}. The provider wrote it, so it is evidence,
		// unlike the bare status of a gateway page. 5xx codes name no cause.
		if (Type.Len() == 3 && Type.IsNumeric())
		{
			switch (FCString::Atoi(*Type))
			{
			case 400: return TEXT("invalid_request");
			case 401: return TEXT("authentication_failed");
			case 402: return TEXT("insufficient_credits");
			case 403: return TEXT("permission_denied");
			case 404: return TEXT("resource_not_found");
			case 408: return TEXT("provider_timeout");
			case 413: return TEXT("request_too_large");
			case 429: return TEXT("rate_limited");
			default: break;
			}
		}
		// provider_error, stream_error and connection_error are this plugin's
		// placeholders for "nothing was extracted": no evidence, no reason.
		return Unknown;
	}

	FString ReasonForCurlExit(int32 ExitCode)
	{
		if (ExitCode == 28) return TEXT("network_timeout");
		if (ExitCode == 5 || ExitCode == 6) return TEXT("dns_failure");
		if (ExitCode == 7) return TEXT("connection_failed");
		if (IsTlsExitCode(ExitCode)) return TEXT("tls_error");
		if (ExitCode == 16 || ExitCode == 18 || ExitCode == 52 || ExitCode == 55 || ExitCode == 56 || ExitCode == 92)
		{
			return TEXT("connection_lost");
		}
		return FString();
	}

	FString StageForAttempt(bool bExecOk, int32 ExitCode, int32 ResponseCode, double ConnectSeconds)
	{
		if (!bExecOk) return StagePreRequest;
		if (ResponseCode <= 0)
		{
			if (ExitCode == 5 || ExitCode == 6 || ExitCode == 7 || IsTlsExitCode(ExitCode)) return StageConnect;
			if (ExitCode != 0 && ConnectSeconds == 0.0) return StageConnect;
			if (ConnectSeconds > 0.0) return StageAwaitingResponse;
			return Unknown;
		}
		return ResponseCode == 200 ? StageStream : StageHttpResponse;
	}

	void MarkAttempt(FModelCallOutcome& Outcome, bool bExecOk, int32 ExitCode, int32 ResponseCode, double ConnectSeconds)
	{
		Outcome.FailureStage = StageForAttempt(bExecOk, ExitCode, ResponseCode, ConnectSeconds);
		if (!bExecOk)
		{
			Outcome.FailureReason = TEXT("transport_unavailable");
			return;
		}
		const FString Network = ReasonForCurlExit(ExitCode);
		Outcome.FailureReason = Network.IsEmpty() ? ReasonForError(Outcome.ErrorType, Outcome.ErrorMessage) : Network;
	}

	void Mark(FModelCallOutcome& Outcome, const TCHAR* Stage)
	{
		Outcome.FailureStage = Stage;
		Outcome.FailureReason = ReasonForError(Outcome.ErrorType, Outcome.ErrorMessage);
	}

	FString ReasonForOutcome(const FModelCallOutcome& Outcome)
	{
		if (Outcome.FailureReason.IsEmpty()) return ReasonForError(Outcome.ErrorType, Outcome.ErrorMessage);
		return Reasons().Contains(Outcome.FailureReason) ? Outcome.FailureReason : FString(Unknown);
	}

	bool IsTlsExit(int32 ExitCode)
	{
		return IsTlsExitCode(ExitCode);
	}

	FString TransportMessage(int32 ExitCode, int32 ResponseCode)
	{
		const FString Reason = ReasonForCurlExit(ExitCode);
		if (ResponseCode == 200)
		{
			if (Reason == TEXT("network_timeout"))
			{
				return TEXT("The model provider stopped sending its response and the request timed out. No partial tool calls were executed.");
			}
			return TEXT("The connection to the model provider dropped in the middle of its response. No partial tool calls were executed.");
		}
		if (Reason == TEXT("network_timeout"))
		{
			return TEXT("The model provider did not answer before the request timed out. Check your connection, or try again later.");
		}
		if (Reason == TEXT("dns_failure"))
		{
			return TEXT("Could not resolve the model provider's address. Check the base URL and your connection.");
		}
		if (Reason == TEXT("tls_error"))
		{
			return TEXT("The secure (TLS) connection to the model provider failed. A proxy, VPN, antivirus or custom certificate on this machine may be intercepting HTTPS.");
		}
		if (Reason == TEXT("connection_lost"))
		{
			return TEXT("The connection to the model provider dropped before it answered. Check your connection, then try again.");
		}
		return TEXT("Could not connect to the selected model provider. Check its address and your connection.");
	}

	FString LocalTimeoutMessage(int32 ResponseCode, int32 IdleSeconds, int32 CeilingSeconds)
	{
		auto Duration = [](int32 Seconds)
		{
			return Seconds % 60 == 0
				? FString::Printf(TEXT("%d %s"), Seconds / 60, Seconds == 60 ? TEXT("minute") : TEXT("minutes"))
				: FString::Printf(TEXT("%d seconds"), Seconds);
		};
		if (ResponseCode == 200)
		{
			return FString::Printf(TEXT("The local model was too slow to finish its answer. Kismet stops after %s without output, or %s for one answer. No partial tool calls were executed."),
				*Duration(IdleSeconds), *Duration(CeilingSeconds));
		}
		return FString::Printf(TEXT("The local model did not start answering within %s. It was probably still reading the prompt, which is slow when the model does not fit in GPU memory."),
			*Duration(IdleSeconds));
	}

	int32 MaxRetriesFor(const FModelCallOutcome& Outcome, int32 ConfiguredMax)
	{
		const int32 Capped = FMath::Min(1, ConfiguredMax);
		const FString Reason = ReasonForOutcome(Outcome);
		if (Reason == TEXT("rate_limited") || Reason == TEXT("overloaded") || Reason == TEXT("provider_internal_error"))
		{
			return ConfiguredMax;
		}
		if (Reason == TEXT("tls_error") || Reason == TEXT("network_timeout") || Outcome.FailureStage == StageStream)
		{
			return Capped;
		}
		return ConfiguredMax;
	}

	FString ApiTypeName(EKismetAIWireProtocol Protocol)
	{
		switch (Protocol)
		{
		case EKismetAIWireProtocol::AnthropicMessages: return TEXT("anthropic_messages");
		case EKismetAIWireProtocol::OpenAIResponses: return TEXT("openai_responses");
		case EKismetAIWireProtocol::OpenAIChat: return TEXT("openai_chat");
		}
		return Unknown;
	}

	const TSet<FString>& ApiTypes()
	{
		static const TSet<FString> Set = {TEXT("anthropic_messages"), TEXT("openai_responses"), TEXT("openai_chat"), Unknown};
		return Set;
	}
}
