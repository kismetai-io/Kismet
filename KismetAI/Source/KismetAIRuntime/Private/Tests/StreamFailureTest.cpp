// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// Failures with HTTP status 0 or 200 seen in production telemetry (Dec 2026):
// most failed runs made six requests in about twenty seconds and failed the
// same way each time. Each test pins one cause:
//   - a stream whose events carry their name only in data.type (no "event:");
//   - "data:" / "event:" lines without the optional space;
//   - a stream that ends without the blank line closing its last event;
//   - a 200 body that is a JSON error or a non-streamed completion;
//   - a 200 stream cut or stalled mid-response (was "Could not connect", fatal);
//   - TLS failures retried five times with a generic message;
//   - a fixed five-minute ceiling on every call, streaming or not.

#include "KismetAIApiFailure.h"
#include "KismetAIAgent.h"
#include "KismetAIModelClient.h"
#include "KismetAILLMProvider.h"
#include "KismetAISSEParser.h"
#include "Dom/JsonObject.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace KismetAIStreamFailureTest
{
	constexpr auto Flags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	// One attempt through the production decoder and classifier.
	FModelCallOutcome Classify(const FString& ProviderId, const FString& Raw, int32 ExitCode = 0,
		int32 HttpStatus = 200, double ConnectSeconds = 0.1, int32 LocalIdleTimeoutSeconds = 0)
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
			/*bExecOk=*/true, /*bCancelled=*/false, ConnectSeconds, LocalIdleTimeoutSeconds);
	}

	FString TextOf(const FModelCallOutcome& Outcome)
	{
		FString Out;
		for (const FAgentContentPart& Part : Outcome.AssistantMessage.Parts)
		{
			if (Part.Type == EAgentPartType::Text) Out += Part.Text;
		}
		return Out;
	}

	// An Anthropic Messages stream. bEventLines=false drops every "event:" line,
	// as some Anthropic-compatible servers and proxies do.
	FString AnthropicStream(bool bEventLines)
	{
		const TCHAR* Events[][2] = {
			{TEXT("message_start"), TEXT("{\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":5,\"output_tokens\":0}}}")},
			{TEXT("content_block_start"), TEXT("{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}")},
			{TEXT("content_block_delta"), TEXT("{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"Hello\"}}")},
			{TEXT("content_block_stop"), TEXT("{\"type\":\"content_block_stop\",\"index\":0}")},
			{TEXT("message_delta"), TEXT("{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":1}}")},
			{TEXT("message_stop"), TEXT("{\"type\":\"message_stop\"}")},
		};
		FString Out;
		for (const auto& Event : Events)
		{
			if (bEventLines) Out += FString::Printf(TEXT("event: %s\n"), Event[0]);
			Out += FString::Printf(TEXT("data: %s\n\n"), Event[1]);
		}
		return Out;
	}

	const TCHAR* const ResponsesBody =
		TEXT("data: {\"type\":\"response.output_text.delta\",\"item_id\":\"m1\",\"delta\":\"Hi\"}\n\n")
		TEXT("data: {\"type\":\"response.output_item.done\",\"item\":{\"type\":\"message\",\"id\":\"m1\",\"content\":[{\"type\":\"output_text\",\"text\":\"Hi\"}]}}\n\n");
	const TCHAR* const ResponsesCompleted =
		TEXT("{\"type\":\"response.completed\",\"response\":{\"usage\":{\"input_tokens\":3,\"output_tokens\":1}}}");
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_TypeOnlyInData, "KismetAI.StreamFailure.EventTypeOnlyInData", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_TypeOnlyInData::RunTest(const FString& Parameters)
{
	using namespace KismetAIStreamFailureTest;
	// Ollama, LM Studio and DeepSeek all use the Anthropic Messages adapter.
	for (const TCHAR* Provider : {TEXT("ollama"), TEXT("lmstudio"), TEXT("deepseek")})
	{
		const FModelCallOutcome WithEvents = Classify(Provider, AnthropicStream(true));
		TestEqual(FString::Printf(TEXT("%s: event lines succeed"), Provider), WithEvents.Result, EModelCallResult::Success);
		const FModelCallOutcome DataOnly = Classify(Provider, AnthropicStream(false));
		TestEqual(FString::Printf(TEXT("%s: data.type alone succeeds"), Provider), DataOnly.Result, EModelCallResult::Success);
		TestEqual(FString::Printf(TEXT("%s: text survives"), Provider), TextOf(DataOnly), FString(TEXT("Hello")));
	}

	const FModelCallOutcome AnthropicError = Classify(TEXT("ollama"),
		TEXT("data: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"busy\"}}\n\n"));
	TestEqual(TEXT("data-only error event is recognized"), AnthropicError.ErrorType, FString(TEXT("overloaded_error")));
	TestEqual(TEXT("its reason is kept"), AnthropicError.FailureReason, FString(TEXT("overloaded")));

	const FModelCallOutcome Responses = Classify(TEXT("openai"),
		FString(ResponsesBody) + TEXT("data: ") + ResponsesCompleted + TEXT("\n\n"));
	TestEqual(TEXT("Responses without event lines succeeds"), Responses.Result, EModelCallResult::Success);
	TestEqual(TEXT("Responses text survives"), TextOf(Responses), FString(TEXT("Hi")));

	const FModelCallOutcome Failed = Classify(TEXT("openai"),
		TEXT("data: {\"type\":\"response.failed\",\"response\":{\"error\":{\"code\":\"server_error\",\"message\":\"boom\"}}}\n\n"));
	TestEqual(TEXT("Responses failure without event line is recognized"), Failed.ErrorType, FString(TEXT("server_error")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_FieldsWithoutSpace, "KismetAI.StreamFailure.FieldsWithoutSpace", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_FieldsWithoutSpace::RunTest(const FString& Parameters)
{
	using namespace KismetAIStreamFailureTest;
	const FString Tight = AnthropicStream(true).Replace(TEXT("event: "), TEXT("event:")).Replace(TEXT("data: "), TEXT("data:"));
	const FModelCallOutcome Outcome = Classify(TEXT("anthropic"), Tight);
	TestEqual(TEXT("\"data:{\" and \"event:x\" are valid SSE"), Outcome.Result, EModelCallResult::Success);
	TestEqual(TEXT("text survives"), TextOf(Outcome), FString(TEXT("Hello")));

	const FModelCallOutcome Chat = Classify(TEXT("openrouter"),
		TEXT("data:{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\ndata:[DONE]\n\n"));
	TestEqual(TEXT("OpenAI Chat without the space succeeds"), Chat.Result, EModelCallResult::Success);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_LastEventUnterminated, "KismetAI.StreamFailure.LastEventWithoutBlankLine", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_LastEventUnterminated::RunTest(const FString& Parameters)
{
	using namespace KismetAIStreamFailureTest;
	// The terminal event arrives, then the server closes without the blank line.
	const FModelCallOutcome Responses = Classify(TEXT("openai"),
		FString(ResponsesBody) + TEXT("event: response.completed\ndata: ") + ResponsesCompleted + TEXT("\n"));
	TestEqual(TEXT("Responses: terminal event with one newline completes"), Responses.Result, EModelCallResult::Success);

	const FModelCallOutcome NoNewline = Classify(TEXT("openai"),
		FString(ResponsesBody) + TEXT("event: response.completed\ndata: ") + ResponsesCompleted);
	TestEqual(TEXT("Responses: terminal event with no newline completes"), NoNewline.Result, EModelCallResult::Success);

	FString Anthropic = AnthropicStream(true);
	Anthropic.LeftChopInline(1);  // drop the final blank line
	TestEqual(TEXT("Anthropic: message_stop without blank line completes"),
		Classify(TEXT("anthropic"), Anthropic).Result, EModelCallResult::Success);

	const FModelCallOutcome Chat = Classify(TEXT("openrouter"),
		TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n"));
	TestEqual(TEXT("OpenAI Chat: finish chunk without blank line or [DONE] completes"), Chat.Result, EModelCallResult::Success);

	// A line cut mid-JSON still never becomes an event.
	const FModelCallOutcome Cut = Classify(TEXT("openrouter"),
		TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},\"finish_rea"));
	TestEqual(TEXT("a partial line stays an incomplete stream"), Cut.ErrorType, FString(TEXT("incomplete_stream")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_JsonBodyOn200, "KismetAI.StreamFailure.JsonBodyOn200", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_JsonBodyOn200::RunTest(const FString& Parameters)
{
	using namespace KismetAIStreamFailureTest;
	const FModelCallOutcome ChatError = Classify(TEXT("openrouter"),
		TEXT("{\"error\":{\"message\":\"Upstream rate limit\",\"code\":\"rate_limit_exceeded\"}}"));
	TestEqual(TEXT("JSON error on 200 is a provider error"), ChatError.ErrorType, FString(TEXT("rate_limit_exceeded")));
	TestEqual(TEXT("its message reaches the user"), ChatError.ErrorMessage, FString(TEXT("Upstream rate limit")));
	TestEqual(TEXT("its reason is kept"), ChatError.FailureReason, FString(TEXT("rate_limited")));
	TestEqual(TEXT("stage: stream"), ChatError.FailureStage, FString(TEXT("stream")));

	const FModelCallOutcome AnthropicError = Classify(TEXT("lmstudio"),
		TEXT("{\"type\":\"error\",\"error\":{\"type\":\"invalid_request_error\",\"message\":\"No models loaded\"}}"));
	TestEqual(TEXT("Anthropic-shaped JSON error on 200"), AnthropicError.FailureReason, FString(TEXT("model_not_found")));

	const FModelCallOutcome Whole = Classify(TEXT("openrouter"),
		TEXT("{\"id\":\"c1\",\"object\":\"chat.completion\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\",\"content\":\"hi\"},\"finish_reason\":\"stop\"}]}"));
	TestEqual(TEXT("non-streamed completion is named"), Whole.ErrorType, FString(TEXT("non_stream_response")));
	TestEqual(TEXT("and not retried"), Whole.Result, EModelCallResult::FatalError);
	TestEqual(TEXT("reason is in the telemetry vocabulary"), KismetAIApiFailure::ReasonForOutcome(Whole), FString(TEXT("non_stream_response")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_CutAfter200, "KismetAI.StreamFailure.CutAfter200IsRetryable", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_CutAfter200::RunTest(const FString& Parameters)
{
	using namespace KismetAIStreamFailureTest;
	AddExpectedError(TEXT("LLM API returned status"), EAutomationExpectedErrorFlags::Contains, 0);
	FString Partial = AnthropicStream(true);
	Partial.LeftInline(Partial.Find(TEXT("event: message_delta")));

	const FModelCallOutcome Stalled = Classify(TEXT("anthropic"), Partial, 28, 200);
	TestEqual(TEXT("stall: retryable, not fatal"), Stalled.Result, EModelCallResult::RetryableError);
	TestEqual(TEXT("stall reason"), Stalled.FailureReason, FString(TEXT("network_timeout")));
	TestTrue(TEXT("stall message says it timed out mid-response"), Stalled.ErrorMessage.Contains(TEXT("stopped sending")));
	TestFalse(TEXT("no 'could not connect' after a 200"), Stalled.ErrorMessage.Contains(TEXT("connect")));

	const FModelCallOutcome Dropped = Classify(TEXT("anthropic"), Partial, 56, 200);
	TestEqual(TEXT("drop: retryable"), Dropped.Result, EModelCallResult::RetryableError);
	TestEqual(TEXT("drop reason"), Dropped.FailureReason, FString(TEXT("connection_lost")));
	TestEqual(TEXT("drop stage"), Dropped.FailureStage, FString(TEXT("stream")));

	const FModelCallOutcome ErrorThenClose = Classify(TEXT("openrouter"),
		TEXT("data: {\"error\":{\"message\":\"Provider returned error\",\"code\":\"server_error\"}}\n\n"), 18, 200);
	TestEqual(TEXT("the provider's in-stream error wins over the curl exit"), ErrorThenClose.ErrorType, FString(TEXT("server_error")));
	TestEqual(TEXT("and gives the reason"), ErrorThenClose.FailureReason, FString(TEXT("provider_internal_error")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_TransportMessages, "KismetAI.StreamFailure.TransportFailuresAreNamed", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_TransportMessages::RunTest(const FString& Parameters)
{
	using namespace KismetAIStreamFailureTest;
	AddExpectedError(TEXT("LLM API returned status"), EAutomationExpectedErrorFlags::Contains, 0);
	const FModelCallOutcome Tls = Classify(TEXT("openrouter"), FString(), 35, 0, 0.1);
	TestEqual(TEXT("TLS: one quick retry, not five with backoff"), Tls.Result, EModelCallResult::NetworkUnreachable);
	TestTrue(TEXT("TLS message names TLS"), Tls.ErrorMessage.Contains(TEXT("TLS")));
	TestEqual(TEXT("TLS reason"), Tls.FailureReason, FString(TEXT("tls_error")));
	TestEqual(TEXT("cert failure is TLS too"), Classify(TEXT("openrouter"), FString(), 60, 0, 0.1).Result, EModelCallResult::NetworkUnreachable);

	TestTrue(TEXT("timeout before any answer"), Classify(TEXT("anthropic"), FString(), 28, 0, 0.2).ErrorMessage.Contains(TEXT("did not answer")));
	TestTrue(TEXT("DNS"), Classify(TEXT("anthropic"), FString(), 6, 0, 0.0).ErrorMessage.Contains(TEXT("resolve")));
	TestTrue(TEXT("reset before answer"), Classify(TEXT("anthropic"), FString(), 56, 0, 0.2).ErrorMessage.Contains(TEXT("dropped")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_RetryBudget, "KismetAI.StreamFailure.RepeatingFailuresRetryOnce", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_RetryBudget::RunTest(const FString& Parameters)
{
	using namespace KismetAIApiFailure;
	AddExpectedError(TEXT("API call failed after"), EAutomationExpectedErrorFlags::Contains, 0);
	auto Make = [](const TCHAR* Stage, const TCHAR* Reason)
	{
		FModelCallOutcome Outcome;
		Outcome.Result = EModelCallResult::RetryableError;
		Outcome.FailureStage = Stage;
		Outcome.FailureReason = Reason;
		return Outcome;
	};
	TestEqual(TEXT("incomplete stream"), MaxRetriesFor(Make(StageStream, TEXT("incomplete_stream")), 5), 1);
	TestEqual(TEXT("unknown in-stream error"), MaxRetriesFor(Make(StageStream, TEXT("unknown")), 5), 1);
	TestEqual(TEXT("TLS"), MaxRetriesFor(Make(StageConnect, TEXT("tls_error")), 5), 1);
	TestEqual(TEXT("timeout"), MaxRetriesFor(Make(StageAwaitingResponse, TEXT("network_timeout")), 5), 1);
	TestEqual(TEXT("rate limit in stream keeps the budget"), MaxRetriesFor(Make(StageStream, TEXT("rate_limited")), 5), 5);
	TestEqual(TEXT("overload keeps the budget"), MaxRetriesFor(Make(StageHttpResponse, TEXT("overloaded")), 5), 5);
	TestEqual(TEXT("HTTP 5xx keeps the budget"), MaxRetriesFor(Make(StageHttpResponse, TEXT("unknown")), 5), 5);
	TestEqual(TEXT("never above the configured budget"), MaxRetriesFor(Make(StageStream, TEXT("incomplete_stream")), 0), 0);

	// Through the production retry loop: a stream that repeats its failure
	// makes two requests, not six.
	FKismetAIAgentConfig Config;
	Config.ProviderId = TEXT("anthropic");
	Config.Model = TEXT("claude-sonnet-4-6");
	Config.MaxRetries = 5;
	Config.RetryBaseDelayMs = 1.0;
	Config.RetryMaxDelayMs = 1.0;
	const FModelCallRequest Request({}, {}, TEXT("fixed"), Config);
	int32 Calls = 0;
	const FModelCallOutcome Result = FKismetAICurlModelClient::RunRetryLoop(Request, {},
		[&](const FModelCallRequest&)
		{
			++Calls;
			FModelCallOutcome Out = Make(StageStream, TEXT("incomplete_stream"));
			Out.ErrorType = TEXT("incomplete_stream");
			return Out;
		}, [] { return false; });
	TestEqual(TEXT("one retry for a repeating stream failure"), Calls, 2);
	TestEqual(TEXT("its reason survives"), Result.FailureReason, FString(TEXT("incomplete_stream")));

	Calls = 0;
	FKismetAICurlModelClient::RunRetryLoop(Request, {},
		[&](const FModelCallRequest&) { ++Calls; return Make(StageHttpResponse, TEXT("overloaded")); }, [] { return false; });
	TestEqual(TEXT("overload still uses the full budget"), Calls, 6);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_Timeouts, "KismetAI.StreamFailure.IdleTimeoutNotTotalTimeout", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_Timeouts::RunTest(const FString& Parameters)
{
	const FString Cloud = FKismetAICurlModelClient::BuildCurlArgs(TEXT("https://x/v1"), TEXT("/c"), TEXT("/b"), TEXT("/o"));
	TestFalse(TEXT("no five-minute ceiling on a stream that keeps sending"), Cloud.Contains(TEXT("--max-time 300 ")));
	TestTrue(TEXT("silence limit"), Cloud.Contains(TEXT("--speed-limit 1 --speed-time 300")));
	TestTrue(TEXT("one-hour ceiling"), Cloud.Contains(TEXT("--max-time 3600")));
	TestTrue(TEXT("connect timeout kept"), Cloud.Contains(TEXT("--connect-timeout 10")));
	const FString Local = FKismetAICurlModelClient::BuildCurlArgs(TEXT("http://localhost:11434"), TEXT("/c"), TEXT("/b"), TEXT("/o"),
		7200, 7200 + FKismetAICurlModelClient::MaxCallSeconds);
	TestTrue(TEXT("the local silence limit is passed on"), Local.Contains(TEXT("--speed-time 7200 ")));
	TestTrue(TEXT("with a ceiling above it"), Local.Contains(TEXT("--max-time 10800 ")));
	TestTrue(TEXT("a ceiling never undercuts the silence limit"), FKismetAICurlModelClient::BuildCurlArgs(
		TEXT("http://x"), TEXT("/c"), TEXT("/b"), TEXT("/o"), 7200).Contains(TEXT("--max-time 7200 ")));

	FKismetAIAgentConfig Config;
	Config.LocalIdleTimeoutSeconds = 5400;
	for (const TCHAR* Cloud2 : { TEXT("anthropic"), TEXT("openrouter") })
	{
		Config.ProviderId = Cloud2;
		TestEqual(TEXT("cloud silence limit is fixed"), FKismetAICurlModelClient::IdleTimeoutFor(Config), 300);
		TestEqual(TEXT("cloud ceiling is fixed"), FKismetAICurlModelClient::MaxCallSecondsFor(Config), 3600);
	}
	for (const TCHAR* LocalId : { TEXT("ollama"), TEXT("lmstudio"), TEXT("custom-openai") })
	{
		Config.ProviderId = LocalId;
		TestEqual(TEXT("local silence limit is the setting"), FKismetAICurlModelClient::IdleTimeoutFor(Config), 5400);
		TestEqual(TEXT("local ceiling sits above it"), FKismetAICurlModelClient::MaxCallSecondsFor(Config), 9000);
	}
	TestTrue(TEXT("the default is longer than the old 15 minutes"), FKismetAIAgentConfig().LocalIdleTimeoutSeconds >= 3600);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_LocalTimeout, "KismetAI.StreamFailure.LocalTimeoutBlamesTheModel", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_LocalTimeout::RunTest(const FString& Parameters)
{
	using namespace KismetAIStreamFailureTest;
	AddExpectedError(TEXT("LLM API returned status"), EAutomationExpectedErrorFlags::Contains, 0);
	const FModelCallOutcome Silent = Classify(TEXT("ollama"), FString(), 28, 0, 0.01, 5400);
	TestTrue(TEXT("marked as a slow local model"), Silent.bLocalModelTimeout);
	TestTrue(TEXT("says how long it waited"), Silent.ErrorMessage.Contains(TEXT("did not start answering within 90 minutes")));
	TestFalse(TEXT("does not blame the network"), Silent.ErrorMessage.Contains(TEXT("connection")));
	TestEqual(TEXT("still a network_timeout for telemetry"), Silent.FailureReason, FString(TEXT("network_timeout")));
	TestEqual(TEXT("still one retry"), KismetAIApiFailure::MaxRetriesFor(Silent, 5), 1);
	const FUserFacingError Shown = FKismetAIAgent::BuildUserFacingError(Silent);
	TestTrue(TEXT("names the setting"), FString::Join(Shown.Suggestions, TEXT("|")).Contains(TEXT("local_idle_timeout_seconds")));

	FString Partial = AnthropicStream(true);
	Partial.LeftInline(Partial.Find(TEXT("event: message_delta")));
	const FModelCallOutcome Cut = Classify(TEXT("ollama"), Partial, 28, 200, 0.01, 3600);
	TestTrue(TEXT("mid-answer: too slow to finish"), Cut.ErrorMessage.Contains(TEXT("too slow to finish")));
	TestTrue(TEXT("mid-answer: both limits named"), Cut.ErrorMessage.Contains(TEXT("60 minutes")) && Cut.ErrorMessage.Contains(TEXT("120 minutes")));

	const FModelCallOutcome NoConnection = Classify(TEXT("ollama"), FString(), 28, 0, 0.0, 3600);
	TestFalse(TEXT("a connect timeout is not a slow model"), NoConnection.bLocalModelTimeout);
	const FModelCallOutcome Cloud = Classify(TEXT("anthropic"), FString(), 28, 0, 0.2);
	TestFalse(TEXT("cloud wording unchanged"), Cloud.bLocalModelTimeout || Cloud.ErrorMessage.Contains(TEXT("local")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_FinalUsage, "KismetAI.StreamFailure.FinalInputCountWins", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_FinalUsage::RunTest(const FString& Parameters)
{
	using namespace KismetAIStreamFailureTest;
	auto Usage = [](const TCHAR* Start, const TCHAR* Final)
	{
		const FString Raw = FString::Printf(TEXT("event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":{%s}}}\n\n")
			TEXT("event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"ok\"}}\n\n")
			TEXT("event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n")
			TEXT("event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{%s}}\n\n")
			TEXT("event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n"), Start, Final);
		return Classify(TEXT("anthropic"), Raw).Response->GetObjectField(TEXT("usage"));
	};
	const auto Ollama = Usage(TEXT("\"input_tokens\":4747,\"output_tokens\":0"), TEXT("\"input_tokens\":3604,\"output_tokens\":9"));
	TestEqual(TEXT("Ollama: the final count replaces the estimate"), Ollama->GetIntegerField(TEXT("input_tokens")), 3604);
	TestEqual(TEXT("Ollama: output"), Ollama->GetIntegerField(TEXT("output_tokens")), 9);

	const TCHAR* Cached = TEXT("\"input_tokens\":12,\"cache_read_input_tokens\":9000,\"cache_creation_input_tokens\":300,\"output_tokens\":1");
	const auto OutputOnly = Usage(Cached, TEXT("\"output_tokens\":50"));
	TestEqual(TEXT("output-only closing usage keeps the input"), OutputOnly->GetIntegerField(TEXT("input_tokens")), 12);
	TestEqual(TEXT("and the cache read"), OutputOnly->GetIntegerField(TEXT("cache_read_input_tokens")), 9000);
	TestEqual(TEXT("and the cache write"), OutputOnly->GetIntegerField(TEXT("cache_creation_input_tokens")), 300);
	const auto Repeated = Usage(Cached, TEXT("\"input_tokens\":12,\"cache_read_input_tokens\":9000,\"cache_creation_input_tokens\":300,\"output_tokens\":50"));
	TestEqual(TEXT("repeated cumulative counts are not added up"), Repeated->GetIntegerField(TEXT("cache_read_input_tokens")), 9000);
	const auto Zeroed = Usage(Cached, TEXT("\"input_tokens\":0,\"cache_read_input_tokens\":0,\"output_tokens\":50"));
	TestEqual(TEXT("a zero does not erase the opening count"), Zeroed->GetIntegerField(TEXT("input_tokens")), 12);
	TestEqual(TEXT("nor the cache read"), Zeroed->GetIntegerField(TEXT("cache_read_input_tokens")), 9000);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FStreamFailure_FirstOutput, "KismetAI.StreamFailure.FirstOutputIsReportedOnce", KismetAIStreamFailureTest::Flags)
bool FStreamFailure_FirstOutput::RunTest(const FString& Parameters)
{
	auto Count = [](const TCHAR* ProviderId, const FString& Raw)
	{
		FKismetAIAgentConfig Config;
		Config.ProviderId = ProviderId;
		Config.Model = TEXT("fixture-model");
		TUniquePtr<ILLMProvider> Provider = MakeProviderForConfig(Config);
		TSharedPtr<ILLMStreamState> State = Provider->CreateStreamState();
		int32 Fired = 0;
		FModelCallbacks Callbacks;
		Callbacks.OnFirstOutput = [&Fired]() { ++Fired; };
		FKismetAIStreamDecoder Decoder(*State, Callbacks);
		FTCHARToUTF8 Bytes(*Raw);
		Decoder.Feed(reinterpret_cast<const uint8*>(Bytes.Get()), Bytes.Length());
		Decoder.Finish();
		return Fired;
	};
	const FString Start = TEXT("event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":5}}}\n\n");
	TestEqual(TEXT("headers and pings are not output"), Count(TEXT("ollama"), Start + TEXT("event: ping\ndata: {\"type\":\"ping\"}\n\n")), 0);
	TestEqual(TEXT("a whole text answer fires once"), Count(TEXT("ollama"), KismetAIStreamFailureTest::AnthropicStream(true)), 1);
	TestEqual(TEXT("a tool call with no text fires"), Count(TEXT("ollama"), Start
		+ TEXT("event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"tool_use\",\"id\":\"t\",\"name\":\"n\",\"input\":{}}}\n\n")), 1);
	const FString Role = TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n");
	TestEqual(TEXT("Chat: a role-only chunk is not output"), Count(TEXT("custom-openai"), Role), 0);
	TestEqual(TEXT("Chat: reasoning is"), Count(TEXT("custom-openai"), Role
		+ TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"hm\"}}]}\n\n")), 1);
	return true;
}

#endif
