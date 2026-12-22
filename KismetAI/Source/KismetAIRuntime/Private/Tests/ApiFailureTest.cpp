// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// api_error telemetry: every failed model call carries a stage and a
// normalized reason that survive SafeProjection, so a network timeout, an
// unavailable model and an error inside an HTTP 200 stream are told apart
// without the provider's free text ever leaving the machine.

#include "KismetAIApiFailure.h"
#include "KismetAIAgent.h"
#include "KismetAIDiagnostics.h"
#include "KismetAIModelClient.h"
#include "KismetAITelemetryInternal.h"
#include "KismetAILLMProvider.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace KismetAIApiFailureTest
{
	constexpr auto Flags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	// One attempt through the production classifier: the provider's stream
	// state decodes Raw, then ClassifyAttempt sees curl's exit code and status.
	FModelCallOutcome Classify(const FString& Raw, int32 ExitCode, int32 HttpStatus, double ConnectSeconds,
		const FString& ProviderId = TEXT("anthropic"))
	{
		FKismetAIAgentConfig Config;
		Config.ProviderId = ProviderId;
		Config.Model = TEXT("fixture-model");
		TUniquePtr<ILLMProvider> Provider = MakeProviderForConfig(Config);
		check(Provider.IsValid());
		TSharedPtr<ILLMStreamState> State = Provider->CreateStreamState();
		const FModelCallbacks Callbacks;
		FKismetAIStreamDecoder Decoder(*State, Callbacks);
		FTCHARToUTF8 Bytes(*Raw);
		Decoder.Feed(reinterpret_cast<const uint8*>(Bytes.Get()), Bytes.Length());
		Decoder.Finish();
		return FKismetAICurlModelClient::ClassifyAttempt(*Provider, *State, Raw, ExitCode, HttpStatus,
			/*bExecOk=*/true, /*bCancelled=*/false, ConnectSeconds);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FApiFailure_NetworkTimeout, "KismetAI.ApiFailure.NetworkTimeout", KismetAIApiFailureTest::Flags)
bool FApiFailure_NetworkTimeout::RunTest(const FString& Parameters)
{
	// ClassifyAttempt logs every non-200 attempt at Error.
	AddExpectedError(TEXT("LLM API returned status"), EAutomationExpectedErrorFlags::Contains, 0);
	using namespace KismetAIApiFailureTest;
	// Connected, then curl's --max-time expired with no status.
	const FModelCallOutcome Waiting = Classify(FString(), 28, 0, 0.21);
	TestEqual(TEXT("timeout after connecting"), Waiting.FailureReason, FString(TEXT("network_timeout")));
	TestEqual(TEXT("stage: awaiting response"), Waiting.FailureStage, FString(TEXT("awaiting_response")));

	// --connect-timeout expired: no connection at all.
	const FModelCallOutcome Connect = Classify(FString(), 28, 0, 0.0);
	TestEqual(TEXT("connect timeout reason"), Connect.FailureReason, FString(TEXT("network_timeout")));
	TestEqual(TEXT("connect timeout stage"), Connect.FailureStage, FString(TEXT("connect")));

	// Timed out mid-stream after a 200.
	const FModelCallOutcome Stream = Classify(TEXT("event: ping\ndata: {}\n\n"), 28, 200, 0.2);
	TestEqual(TEXT("mid-stream timeout reason"), Stream.FailureReason, FString(TEXT("network_timeout")));
	TestEqual(TEXT("mid-stream timeout stage"), Stream.FailureStage, FString(TEXT("stream")));

	TestEqual(TEXT("DNS failure"), Classify(FString(), 6, 0, 0.0).FailureReason, FString(TEXT("dns_failure")));
	TestEqual(TEXT("TLS failure"), Classify(FString(), 60, 0, 0.1).FailureStage, FString(TEXT("connect")));
	TestEqual(TEXT("unknown connect state"), Classify(FString(), 28, 0, -1.0).FailureStage, FString(TEXT("unknown")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FApiFailure_ModelUnavailable, "KismetAI.ApiFailure.ModelUnavailable", KismetAIApiFailureTest::Flags)
bool FApiFailure_ModelUnavailable::RunTest(const FString& Parameters)
{
	// ClassifyAttempt logs every non-200 attempt at Error.
	AddExpectedError(TEXT("LLM API returned status"), EAutomationExpectedErrorFlags::Contains, 0);
	using namespace KismetAIApiFailureTest;
	const FModelCallOutcome Anthropic = Classify(
		TEXT("{\"type\":\"error\",\"error\":{\"type\":\"not_found_error\",\"message\":\"model: claude-nope\"}}"), 0, 404, 0.1);
	TestEqual(TEXT("Anthropic unknown model"), Anthropic.FailureReason, FString(TEXT("model_not_found")));
	TestEqual(TEXT("HTTP stage"), Anthropic.FailureStage, FString(TEXT("http_response")));

	const FModelCallOutcome OpenAI = Classify(
		TEXT("{\"error\":{\"message\":\"The model `gpt-x` does not exist\",\"type\":\"invalid_request_error\",\"code\":\"model_not_found\"}}"),
		0, 404, 0.1, TEXT("openai"));
	TestEqual(TEXT("OpenAI model_not_found"), OpenAI.FailureReason, FString(TEXT("model_not_found")));

	TestEqual(TEXT("OpenRouter invalid model id"),
		KismetAIApiFailure::ReasonForError(FString(), TEXT("foo/bar is not a valid model ID")), FString(TEXT("model_not_found")));
	TestEqual(TEXT("Ollama model not pulled"),
		KismetAIApiFailure::ReasonForError(FString(), TEXT("model \"qwen9\" not found, try pulling it first")), FString(TEXT("model_not_found")));
	TestEqual(TEXT("not_found without a model is not a model error"),
		KismetAIApiFailure::ReasonForError(TEXT("not_found_error"), TEXT("Not found")), FString(TEXT("resource_not_found")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FApiFailure_GoogleErrorBody, "KismetAI.ApiFailure.GoogleErrorBody", KismetAIApiFailureTest::Flags)
bool FApiFailure_GoogleErrorBody::RunTest(const FString& Parameters)
{
	// ClassifyAttempt logs every non-200 attempt at Error.
	AddExpectedError(TEXT("LLM API returned status"), EAutomationExpectedErrorFlags::Contains, 0);
	using namespace KismetAIApiFailureTest;

	// Google's OpenAI-compatible endpoint wraps the error in an array and names
	// it by "status", with the HTTP status as a numeric "code".
	const FModelCallOutcome NotFound = Classify(
		TEXT("[{\"error\":{\"code\":404,\"message\":\"models/gemini-x is not found for API version v1main, or is not supported for generateContent.\",\"status\":\"NOT_FOUND\"}}]"),
		0, 404, 0.1, TEXT("google"));
	TestEqual(TEXT("array body: model not found"), NotFound.FailureReason, FString(TEXT("model_not_found")));
	TestTrue(TEXT("array body: message is read"), NotFound.ErrorMessage.Contains(TEXT("models/gemini-x")));

	const FModelCallOutcome Invalid = Classify(
		TEXT("[{\"error\":{\"code\":400,\"message\":\"Invalid JSON payload received.\",\"status\":\"INVALID_ARGUMENT\"}}]"),
		0, 400, 0.1, TEXT("google"));
	TestEqual(TEXT("array body: INVALID_ARGUMENT"), Invalid.FailureReason, FString(TEXT("invalid_request")));
	TestEqual(TEXT("status becomes the error type"), Invalid.ErrorType, FString(TEXT("invalid_argument")));

	const FModelCallOutcome Limited = Classify(
		TEXT("{\"error\":{\"code\":429,\"message\":\"Quota exceeded for metric.\",\"status\":\"RESOURCE_EXHAUSTED\"}}"),
		0, 429, 0.1, TEXT("google"));
	TestEqual(TEXT("object body: RESOURCE_EXHAUSTED"), Limited.FailureReason, FString(TEXT("rate_limited")));

	TestFalse(TEXT("an array with no object is not an error body"),
		FKismetAICurlModelClient::ParseErrorJson(TEXT("[1,2]")).IsValid());
	TestFalse(TEXT("HTML is not an error body"),
		FKismetAICurlModelClient::ParseErrorJson(TEXT("<html>gateway</html>")).IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FApiFailure_ErrorInside200,"KismetAI.ApiFailure.ErrorInside200", KismetAIApiFailureTest::Flags)
bool FApiFailure_ErrorInside200::RunTest(const FString& Parameters)
{
	using namespace KismetAIApiFailureTest;
	const FModelCallOutcome Overloaded = Classify(
		TEXT("event: error\ndata: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}\n\n"), 0, 200, 0.1);
	TestEqual(TEXT("status stays 200"), Overloaded.HttpStatusCode, 200);
	TestEqual(TEXT("stage: stream"), Overloaded.FailureStage, FString(TEXT("stream")));
	TestEqual(TEXT("reason from the in-stream error type"), Overloaded.FailureReason, FString(TEXT("overloaded")));

	const FModelCallOutcome Cut = Classify(TEXT("event: ping\ndata: {\"type\":\"ping\"}\n\n"), 0, 200, 0.1);
	TestEqual(TEXT("cut stream stage"), Cut.FailureStage, FString(TEXT("stream")));
	TestEqual(TEXT("cut stream reason"), Cut.FailureReason, FString(TEXT("incomplete_stream")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FApiFailure_StatusAloneIsUnknown, "KismetAI.ApiFailure.StatusAloneIsUnknown", KismetAIApiFailureTest::Flags)
bool FApiFailure_StatusAloneIsUnknown::RunTest(const FString& Parameters)
{
	// ClassifyAttempt logs every non-200 attempt at Error.
	AddExpectedError(TEXT("LLM API returned status"), EAutomationExpectedErrorFlags::Contains, 0);
	using namespace KismetAIApiFailureTest;
	for (const int32 Status : { 401, 404, 429, 503 })
	{
		const FModelCallOutcome Outcome = Classify(TEXT("<html>gateway</html>"), 0, Status, 0.1);
		TestEqual(FString::Printf(TEXT("HTTP %d with no error body is unknown"), Status),
			Outcome.FailureReason, FString(TEXT("unknown")));
		TestEqual(TEXT("status is kept"), Outcome.HttpStatusCode, Status);
	}
	TestEqual(TEXT("an in-stream error with no code is unknown"),
		KismetAIApiFailure::ReasonForError(TEXT("stream_error"), TEXT("failed")), FString(TEXT("unknown")));
	return true;
}

// OpenRouter: {"error":{"code":<number>,"message"}}, no type. Every such failure
// used to be reported as unknown.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FApiFailure_NumericCodeInBody, "KismetAI.ApiFailure.NumericCodeInBody", KismetAIApiFailureTest::Flags)
bool FApiFailure_NumericCodeInBody::RunTest(const FString& Parameters)
{
	// ClassifyAttempt logs every non-200 attempt at Error.
	AddExpectedError(TEXT("LLM API returned status"), EAutomationExpectedErrorFlags::Contains, 0);
	using namespace KismetAIApiFailureTest;
	const TPair<int32, const TCHAR*> Cases[] = {
		{401, TEXT("authentication_failed")}, {402, TEXT("insufficient_credits")}, {403, TEXT("permission_denied")},
		{404, TEXT("resource_not_found")}, {429, TEXT("rate_limited")}, {502, TEXT("unknown")}};
	for (const TPair<int32, const TCHAR*>& Case : Cases)
	{
		const FModelCallOutcome Outcome = Classify(FString::Printf(
			TEXT("{\"error\":{\"code\":%d,\"message\":\"Request failed\"}}"), Case.Key), 0, Case.Key, 0.1, TEXT("openrouter"));
		TestEqual(FString::Printf(TEXT("code %d"), Case.Key), Outcome.FailureReason, FString(Case.Value));
	}

	const FModelCallOutcome Model = Classify(
		TEXT("{\"error\":{\"code\":400,\"message\":\"foo/bar is not a valid model ID\"}}"), 0, 400, 0.1, TEXT("openrouter"));
	TestEqual(TEXT("the message outranks the code"), Model.FailureReason, FString(TEXT("model_not_found")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FApiFailure_PayloadSurvivesProjection, "KismetAI.ApiFailure.PayloadSurvivesProjection", KismetAIApiFailureTest::Flags)
bool FApiFailure_PayloadSurvivesProjection::RunTest(const FString& Parameters)
{
	const FString RunId = FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphens).ToLower();
	FModelCallOutcome Outcome;
	Outcome.HttpStatusCode = 0;
	Outcome.AttemptCount = 2;
	Outcome.ErrorType = TEXT("connection_error");
	Outcome.ErrorMessage = TEXT("SECRET_PROVIDER_TEXT https://host.invalid/v1?key=sk-SECRET");
	Outcome.FailureStage = TEXT("awaiting_response");
	Outcome.FailureReason = TEXT("network_timeout");

	const TSharedPtr<FJsonObject> Sent = KismetAIDiagnostics::SafeProjection(FKismetAIAgent::MakeApiErrorPayload(
		Outcome, RunId, TEXT("openrouter"), TEXT("openai_chat"), TEXT("openrouter/deepseek/deepseek-chat"), TEXT("0.10.3")));
	TestEqual(TEXT("run id"), Sent->GetStringField(TEXT("client_run_id")), RunId);
	TestEqual(TEXT("provider"), Sent->GetStringField(TEXT("provider")), FString(TEXT("openrouter")));
	TestEqual(TEXT("api type"), Sent->GetStringField(TEXT("api_type")), FString(TEXT("openai_chat")));
	TestEqual(TEXT("model"), Sent->GetStringField(TEXT("model")), FString(TEXT("openrouter/deepseek/deepseek-chat")));
	TestEqual(TEXT("plugin version"), Sent->GetStringField(TEXT("plugin_version")), FString(TEXT("0.10.3")));
	TestEqual(TEXT("stage"), Sent->GetStringField(TEXT("failure_stage")), FString(TEXT("awaiting_response")));
	TestEqual(TEXT("reason"), Sent->GetStringField(TEXT("failure_reason")), FString(TEXT("network_timeout")));
	TestEqual(TEXT("attempts"), Sent->GetNumberField(TEXT("attempt_count")), 2.0);
	const TSharedPtr<FJsonValue> Status = Sent->TryGetField(TEXT("http_status"));
	TestTrue(TEXT("no response is null, not 0"), Status.IsValid() && Status->Type == EJson::Null);

	FString Json;
	FJsonSerializer::Serialize(Sent.ToSharedRef(), TJsonWriterFactory<>::Create(&Json));
	TestFalse(TEXT("no provider text"), Json.Contains(TEXT("SECRET")));
	TestFalse(TEXT("no URL"), Json.Contains(TEXT("host.invalid")));
	TestFalse(TEXT("no error_message field"), Sent->HasField(TEXT("error_message")));

	Outcome.HttpStatusCode = 200;
	Outcome.FailureReason = TEXT("made up reason");
	Outcome.FailureStage.Empty();
	const TSharedPtr<FJsonObject> Odd = KismetAIDiagnostics::SafeProjection(FKismetAIAgent::MakeApiErrorPayload(
		Outcome, RunId, FString(), TEXT("grpc"), TEXT("claude-sonnet-4-6"), TEXT("not a version")));
	TestEqual(TEXT("status number kept"), Odd->GetNumberField(TEXT("http_status")), 200.0);
	TestEqual(TEXT("off-list reason becomes unknown"), Odd->GetStringField(TEXT("failure_reason")), FString(TEXT("unknown")));
	TestEqual(TEXT("missing stage becomes unknown"), Odd->GetStringField(TEXT("failure_stage")), FString(TEXT("unknown")));
	TestEqual(TEXT("missing provider becomes unknown"), Odd->GetStringField(TEXT("provider")), FString(TEXT("unknown")));
	TestEqual(TEXT("off-list api type becomes unknown"), Odd->GetStringField(TEXT("api_type")), FString(TEXT("unknown")));
	TestFalse(TEXT("malformed version dropped"), Odd->HasField(TEXT("plugin_version")));
	return true;
}

// CreateProc gives curl one pipe for stdout and stderr, so with -sS a failed
// transfer prints "curl: (56) Recv failure: ..." ahead of the -w output. The
// status and time_connect must still be read, or a connection that was made and
// then reset loses its stage.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FApiFailure_WriteOutAfterCurlError, "KismetAI.ApiFailure.WriteOutAfterCurlError", KismetAIApiFailureTest::Flags)
bool FApiFailure_WriteOutAfterCurlError::RunTest(const FString& Parameters)
{
	auto Parse = [](const FString& StdOut, int32& Code, double& Connect)
	{
		FKismetAICurlModelClient::ParseWriteOut(StdOut, Code, Connect);
	};
	int32 Code = -1;
	double Connect = -2.0;

	Parse(TEXT("200 0.084512"), Code, Connect);
	TestEqual(TEXT("plain status"), Code, 200);
	TestEqual(TEXT("plain time_connect"), Connect, 0.084512);

	// Bytes curl 8 wrote for a connection reset by the peer (exit 56).
	Parse(TEXT("curl: (56) Recv failure: Connection reset by peer\n000 0.000502"), Code, Connect);
	TestEqual(TEXT("no status after an error line"), Code, 0);
	TestEqual(TEXT("time_connect after an error line"), Connect, 0.000502);
	TestEqual(TEXT("a reset after connecting is awaiting_response"),
		KismetAIApiFailure::StageForAttempt(true, 56, Code, Connect), FString(TEXT("awaiting_response")));

	Parse(TEXT("curl: (7) Failed to connect to 127.0.0.1 port 9 after 0 ms: Couldn't connect to server\n000 0.000000"), Code, Connect);
	TestEqual(TEXT("refused: no connection"), Connect, 0.0);

	Parse(TEXT("curl: (52) Empty reply from server\r\n000 0.012000\r\n"), Code, Connect);
	TestEqual(TEXT("CRLF output"), Connect, 0.012);
	TestEqual(TEXT("an empty reply after connecting is awaiting_response"),
		KismetAIApiFailure::StageForAttempt(true, 52, Code, Connect), FString(TEXT("awaiting_response")));

	Parse(FString(), Code, Connect);
	TestEqual(TEXT("no output: no status"), Code, 0);
	TestEqual(TEXT("no output: connect unknown"), Connect, -1.0);

	Parse(TEXT("curl: (6) Could not resolve host: api.invalid"), Code, Connect);
	TestEqual(TEXT("error only: no status"), Code, 0);
	TestEqual(TEXT("error only: connect unknown"), Connect, -1.0);
	return true;
}

// runs.stop_reason comes from run_end. A failed run's stop reason used to be the
// raw error type ("connection_error", "stream_error", a provider's own code),
// which SafeProjection drops, so every such run reached the backend without one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FApiFailure_RunEndStopReasonSurvivesProjection, "KismetAI.ApiFailure.RunEndStopReasonSurvivesProjection", KismetAIApiFailureTest::Flags)
bool FApiFailure_RunEndStopReasonSurvivesProjection::RunTest(const FString& Parameters)
{
	auto Sent = [](const FString& Status, const FString& StopReason, const FString& ModelCallReason) -> FString
	{
		TSharedPtr<FJsonObject> Body = MakeShared<FJsonObject>();
		Body->SetStringField(TEXT("status"), Status);
		Body->SetStringField(TEXT("stop_reason"),
			KismetAITelemetryInternal::RunEndStopReason(Status, StopReason, ModelCallReason));
		FString Out;
		return KismetAIDiagnostics::SafeProjection(Body)->TryGetStringField(TEXT("stop_reason"), Out) ? Out : TEXT("<dropped>");
	};

	{
		TSharedPtr<FJsonObject> Raw = MakeShared<FJsonObject>();
		Raw->SetStringField(TEXT("stop_reason"), TEXT("connection_error"));
		TestFalse(TEXT("a raw error type is not admitted on its own"),
			KismetAIDiagnostics::SafeProjection(Raw)->HasField(TEXT("stop_reason")));
	}

	TestEqual(TEXT("a failed model call reports its reason"),
		Sent(TEXT("failed"), TEXT("connection_error"), TEXT("network_timeout")), FString(TEXT("network_timeout")));
	TestEqual(TEXT("an error inside a 200 stream"),
		Sent(TEXT("failed"), TEXT("stream_error"), TEXT("rate_limited")), FString(TEXT("rate_limited")));
	TestEqual(TEXT("a model call without evidence is an explicit unknown"),
		Sent(TEXT("failed"), TEXT("provider_error"), TEXT("unknown")), FString(TEXT("unknown")));
	TestEqual(TEXT("an off-list model-call reason becomes unknown"),
		Sent(TEXT("failed"), TEXT("connection_error"), TEXT("made up")), FString(TEXT("unknown")));
	TestEqual(TEXT("a raw provider type is normalized when no call reason is known"),
		Sent(TEXT("failed"), TEXT("insufficient_quota"), FString()), FString(TEXT("insufficient_credits")));
	TestEqual(TEXT("an unrecognized raw code is an explicit unknown"),
		Sent(TEXT("failed"), TEXT("some_new_provider_code"), FString()), FString(TEXT("unknown")));
	TestEqual(TEXT("a local failure keeps its code"),
		Sent(TEXT("failed"), TEXT("session_journal_write_failed"), FString()), FString(TEXT("session_journal_write_failed")));
	TestEqual(TEXT("a refused resume keeps its code"),
		Sent(TEXT("failed"), TEXT("session_journal_missing"), FString()), FString(TEXT("session_journal_missing")));
	TestEqual(TEXT("max_steps is kept"), Sent(TEXT("failed"), TEXT("max_steps"), FString()), FString(TEXT("max_steps")));
	TestEqual(TEXT("a completed run is untouched"),
		Sent(TEXT("completed"), TEXT("end_turn"), FString()), FString(TEXT("end_turn")));
	TestEqual(TEXT("a cancel wins over an earlier call failure"),
		Sent(TEXT("cancelled"), TEXT("aborted"), TEXT("network_timeout")), FString(TEXT("aborted")));
	return true;
}

#endif
