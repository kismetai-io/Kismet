// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

// Gemini thought signatures on the OpenAI-compatible endpoint.
//
// Gemini 3 and later return a signature on the first tool call of each step,
// in tool_calls[].extra_content.google.thought_signature, and reject the next
// request with a 400 when it is missing. OpenRouter carries the same evidence
// as reasoning_details of type reasoning.encrypted. These tests drive the
// production stream state, request builder, agent loop and session journal
// with scripted streams. All tests under "KismetAI.OpenAIChat.GeminiSignature.*".

#include "KismetAILLMProvider.h"
#include "KismetAIAgentTypes.h"
#include "KismetAIOpenAIChatProvider.h"
#include "KismetAISessionStorage.h"
#include "Fakes/FixtureTransport.h"
#include "Fakes/ScriptedAgentSeams.h"
#include "Misc/AutomationTest.h"

constexpr auto GeminiSignatureFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

namespace GeminiSignatureTestUtil
{
	const TCHAR* const GeminiModel = TEXT("gemini-3.8-flash");

	FKismetAIAgentConfig ConfigFor(const FString& ProviderId, const FString& Model)
	{
		FKismetAIAgentConfig Config;
		Config.ProviderId = ProviderId;
		Config.Model = Model;
		Config.ApiKey = TEXT("fixture-anthropic-key");
		Config.OpenAIApiKey = TEXT("fixture-openai-key");
		Config.ProviderKeys.Add(ProviderId, TEXT("fixture-key"));
		Config.MaxTokens = 4096;
		return Config;
	}

	FKismetAIAgentConfig GoogleConfig(const FString& Model = GeminiModel)
	{
		return ConfigFor(TEXT("google"), Model);
	}

	TSharedPtr<FJsonObject> Parse(const FString& Json)
	{
		TSharedPtr<FJsonObject> Obj;
		FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Obj);
		return Obj;
	}

	int32 Count(const FString& Haystack, const FString& Needle)
	{
		int32 Found = 0;
		for (int32 At = Haystack.Find(Needle); At != INDEX_NONE; At = Haystack.Find(Needle, ESearchCase::CaseSensitive, ESearchDir::FromStart, At + 1))
		{
			++Found;
		}
		return Found;
	}

	// One scripted attempt from raw SSE text, cut into small reads.
	KismetAIFixtureTransport::FScriptedAttempt Attempt(const FString& Sse)
	{
		KismetAIFixtureTransport::FScriptedAttempt Out;
		FTCHARToUTF8 Bytes(*Sse);
		Out.Bytes.Append(reinterpret_cast<const uint8*>(Bytes.Get()), Bytes.Length());
		Out.ChunkSize = 11;
		return Out;
	}

	// Decode one stream with the provider that built the request for Config,
	// in the order FKismetAICurlModelClient::Call uses.
	FModelCallOutcome Decode(const FKismetAIAgentConfig& Config, const FString& Sse)
	{
		TUniquePtr<ILLMProvider> Provider = MakeProviderForConfig(Config);
		FLLMRequestShape Shape;
		Provider->BuildRequestBody(Config, {}, {}, FString(), Shape);
		return KismetAIFixtureTransport::RunAttemptWith(*Provider, Attempt(Sse), FModelCallbacks(), []() { return false; });
	}

	TSharedPtr<FJsonObject> Request(const FKismetAIAgentConfig& Config, const TArray<FAgentMessage>& History)
	{
		TUniquePtr<ILLMProvider> Provider = MakeProviderForConfig(Config);
		FLLMRequestShape Shape;
		return Provider->BuildRequestBody(Config, History, {}, TEXT("system"), Shape);
	}

	// The tool call with this id in a Chat Completions request, or null.
	TSharedPtr<FJsonObject> FindCall(const TSharedPtr<FJsonObject>& Body, const FString& Id)
	{
		const TArray<TSharedPtr<FJsonValue>>* Messages = nullptr;
		if (!Body.IsValid() || !Body->TryGetArrayField(TEXT("messages"), Messages)) return nullptr;
		for (const TSharedPtr<FJsonValue>& Message : *Messages)
		{
			const TArray<TSharedPtr<FJsonValue>>* Calls = nullptr;
			if (!Message->AsObject()->TryGetArrayField(TEXT("tool_calls"), Calls)) continue;
			for (const TSharedPtr<FJsonValue>& Call : *Calls)
			{
				if (Call->AsObject()->GetStringField(TEXT("id")) == Id) return Call->AsObject();
			}
		}
		return nullptr;
	}

	// extra_content.google.thought_signature of a call; empty when absent.
	FString SignatureOf(const TSharedPtr<FJsonObject>& Call)
	{
		const TSharedPtr<FJsonObject>* Extra = nullptr;
		const TSharedPtr<FJsonObject>* Google = nullptr;
		FString Signature;
		if (Call.IsValid() && Call->TryGetObjectField(TEXT("extra_content"), Extra)
			&& (*Extra)->TryGetObjectField(TEXT("google"), Google))
		{
			(*Google)->TryGetStringField(TEXT("thought_signature"), Signature);
		}
		return Signature;
	}

	// Arguments as they appear inside the JSON string on the wire.
	const TCHAR* const BlueprintArgs = TEXT("{\\\"blueprint\\\":\\\"/Game/BP_Fixture\\\"}");

	FString ToolCallChunk(const FString& Id, const FString& Name, const FString& Signature, int32 Index, bool bWithIndex = true,
		const FString& Arguments = TEXT("{}"))
	{
		const FString Extra = Signature.IsEmpty() ? FString()
			: FString::Printf(TEXT("\"extra_content\":{\"google\":{\"thought_signature\":\"%s\"}},"), *Signature);
		const FString IndexField = bWithIndex ? FString::Printf(TEXT("\"index\":%d,"), Index) : FString();
		return FString::Printf(TEXT("{%s%s\"function\":{\"name\":\"%s\",\"arguments\":\"%s\"},\"id\":\"%s\",\"type\":\"function\"}"),
			*IndexField, *Extra, *Name, *Arguments, *Id);
	}

	// One Gemini step: the calls in one chunk, as Google streams them.
	FString GeminiToolStep(const TArray<FString>& Calls)
	{
		return FString::Printf(TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"tool_calls\":[%s]},\"finish_reason\":\"tool_calls\"}]}\n\n")
			TEXT("data: {\"choices\":[],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}\n\ndata: [DONE]\n\n"),
			*FString::Join(Calls, TEXT(",")));
	}

	FString GeminiText(const FString& Text)
	{
		return FString::Printf(TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"%s\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n"), *Text);
	}

	// An assistant turn with two calls and no provider metadata.
	FAgentMessage UnsignedAssistant()
	{
		FAgentMessage Assistant;
		Assistant.Role = EAgentRole::Assistant;
		Assistant.Parts.Add(FAgentContentPart::MakeToolUse(TEXT("call-a"), TEXT("read_blueprint"), MakeShared<FJsonObject>()));
		Assistant.Parts.Add(FAgentContentPart::MakeToolUse(TEXT("call-b"), TEXT("compile_blueprint"), MakeShared<FJsonObject>()));
		return Assistant;
	}

	TArray<FAgentMessage> WithResults(const FAgentMessage& Assistant)
	{
		FAgentMessage Results;
		Results.Role = EAgentRole::User;
		for (const FAgentContentPart& Part : Assistant.Parts)
		{
			if (Part.Type == EAgentPartType::ToolUse)
			{
				Results.Parts.Add(FAgentContentPart::MakeToolResult(Part.ToolUseId, TEXT("ok"), false));
			}
		}
		return { FAgentMessage::MakeText(EAgentRole::User, TEXT("Fix the door.")), Assistant, Results };
	}
}

using namespace GeminiSignatureTestUtil;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeminiSignature_ParallelCapture, "KismetAI.OpenAIChat.GeminiSignature.ParallelCallsCaptureAndReplay", GeminiSignatureFlags)
bool FGeminiSignature_ParallelCapture::RunTest(const FString& Parameters)
{
	// Parallel calls: only the first carries the signature. A later fragment of
	// the first call without extra_content must not erase it.
	const FString Sse = FString(TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"tool_calls\":["))
		+ ToolCallChunk(TEXT("call-a"), TEXT("read_blueprint"), TEXT("SIG_PARALLEL"), 0) + TEXT(",")
		+ ToolCallChunk(TEXT("call-b"), TEXT("compile_blueprint"), FString(), 1)
		+ TEXT("]}}]}\n\n")
		+ TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n");
	const FKismetAIAgentConfig Config = GoogleConfig();
	const FModelCallOutcome Outcome = Decode(Config, Sse);
	if (!TestTrue(TEXT("stream succeeds"), Outcome.Result == EModelCallResult::Success)) return false;

	const FString Canonical = KismetAIFixtureTransport::Condensed(KismetAIAgentCodec::ToAnthropicJson(Outcome.AssistantMessage));
	TestEqual(TEXT("signature stored once"), Count(Canonical, TEXT("SIG_PARALLEL")), 1);
	TestEqual(TEXT("signature never becomes text"), Outcome.AssistantMessage.GetText(), FString());
	for (const FAgentContentPart& Part : Outcome.AssistantMessage.Parts)
	{
		if (Part.Type == EAgentPartType::ToolUse)
		{
			TestFalse(TEXT("tool_use part itself stays provider-neutral"),
				KismetAIFixtureTransport::Condensed(Part.RawJson).Contains(TEXT("extra_content")));
		}
	}

	const TSharedPtr<FJsonObject> Body = Request(Config, WithResults(Outcome.AssistantMessage));
	TestEqual(TEXT("first call replays its signature"), SignatureOf(FindCall(Body, TEXT("call-a"))), FString(TEXT("SIG_PARALLEL")));
	TestFalse(TEXT("second call gets no extra_content"), FindCall(Body, TEXT("call-b"))->HasField(TEXT("extra_content")));
	const FString Wire = KismetAIFixtureTransport::Condensed(Body);
	TestFalse(TEXT("no skip value when the issuer's signature is present"), Wire.Contains(FOpenAIChatProvider::SkipSignatureValue));
	TestFalse(TEXT("replay record itself is not sent"), Wire.Contains(FOpenAIChatProvider::ReplayKind));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeminiSignature_MultiStepLoop, "KismetAI.OpenAIChat.GeminiSignature.MultiStepLoopAndSessionReload", GeminiSignatureFlags)
bool FGeminiSignature_MultiStepLoop::RunTest(const FString& Parameters)
{
	using namespace KismetAIFixtureTransport;
	using namespace KismetAITestFakes;
	// Three steps through the real agent loop: read (signature A, streamed
	// without an index as Google does), compile (signature B), then text.
	FFixtureTransportModelClient Model({
		Attempt(GeminiToolStep({ ToolCallChunk(TEXT("function-call-1"), TEXT("read_blueprint"), TEXT("SIG_STEP_ONE"), 0, /*bWithIndex=*/false, BlueprintArgs) })),
		Attempt(GeminiToolStep({ ToolCallChunk(TEXT("function-call-2"), TEXT("compile_blueprint"), TEXT("SIG_STEP_TWO"), 0, true, BlueprintArgs) })),
		Attempt(GeminiText(TEXT("Done."))) });
	FScriptedToolInvoker Tools;
	Tools.SetTypedResult(TEXT("read_blueprint"), FToolExecutionResult::Success());
	Tools.SetTypedResult(TEXT("compile_blueprint"), FToolExecutionResult::Success());
	FEventRecorder Events;
	FKismetAIAgentConfig Config = GoogleConfig();
	Config.MaxRetries = 0;
	Config.MaxSteps = 6;
	FKismetAIAgent Agent(Tools, Model, Config);
	Agent.RunTask(TEXT("Read and compile the fixture."), Events.MakeCallback());
	struct FSessionCleanup
	{
		FString Id;
		~FSessionCleanup() { FKismetAISessionStorage::DeleteSession(Id); }
	} Cleanup{ Agent.GetSessionId() };

	TestEqual(TEXT("both tools ran"), Tools.CallLog.Num(), 2);
	if (!TestEqual(TEXT("three model requests"), Model.CapturedBodies.Num(), 3)) return false;

	const TSharedPtr<FJsonObject> Second = Parse(Model.CapturedBodies[1]);
	TestEqual(TEXT("step 2 request returns signature A on its call"), SignatureOf(FindCall(Second, TEXT("function-call-1"))), FString(TEXT("SIG_STEP_ONE")));
	const TSharedPtr<FJsonObject> Third = Parse(Model.CapturedBodies[2]);
	TestEqual(TEXT("step 3 request keeps signature A"), SignatureOf(FindCall(Third, TEXT("function-call-1"))), FString(TEXT("SIG_STEP_ONE")));
	TestEqual(TEXT("step 3 request returns signature B on its call"), SignatureOf(FindCall(Third, TEXT("function-call-2"))), FString(TEXT("SIG_STEP_TWO")));
	TestEqual(TEXT("each signature sent once"), Count(Model.CapturedBodies[2], TEXT("SIG_STEP_ONE")), 1);
	TestFalse(TEXT("no skip value in a live Gemini loop"), Model.CapturedBodies[2].Contains(FOpenAIChatProvider::SkipSignatureValue));

	// Save/reload: the journal keeps the replay record, so a resumed session
	// sends the same signatures on the same calls.
	const FSessionSnapshot Snapshot = FKismetAISessionStorage::LoadSession(Cleanup.Id);
	if (!TestTrue(TEXT("journal is readable"), Snapshot.CanResume())) return false;
	const TSharedPtr<FJsonObject> Reloaded = Request(Config, Snapshot.Messages);
	TestEqual(TEXT("reloaded session returns signature A"), SignatureOf(FindCall(Reloaded, TEXT("function-call-1"))), FString(TEXT("SIG_STEP_ONE")));
	TestEqual(TEXT("reloaded session returns signature B"), SignatureOf(FindCall(Reloaded, TEXT("function-call-2"))), FString(TEXT("SIG_STEP_TWO")));

	// The UI and run events never see a signature.
	for (const TPair<FString, FString>& Event : Events.Events)
	{
		TestFalse(FString::Printf(TEXT("event '%s' carries no signature"), *Event.Key), Event.Value.Contains(TEXT("SIG_STEP")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeminiSignature_Unsigned, "KismetAI.OpenAIChat.GeminiSignature.HistoryWithoutSignature", GeminiSignatureFlags)
bool FGeminiSignature_Unsigned::RunTest(const FString& Parameters)
{
	// History saved before signatures were kept, or written by another model:
	// the first call of each step gets Google's documented skip value.
	{
		const TSharedPtr<FJsonObject> Body = Request(GoogleConfig(), WithResults(UnsignedAssistant()));
		TestEqual(TEXT("first unsigned call gets the skip value"), SignatureOf(FindCall(Body, TEXT("call-a"))),
			FString(FOpenAIChatProvider::SkipSignatureValue));
		TestFalse(TEXT("only the first call of the step"), FindCall(Body, TEXT("call-b"))->HasField(TEXT("extra_content")));
	}

	// A signature issued by another Gemini model is not sent to this one.
	{
		const FModelCallOutcome Outcome = Decode(GoogleConfig(TEXT("gemini-4-carbon")),
			GeminiToolStep({ ToolCallChunk(TEXT("call-a"), TEXT("read_blueprint"), TEXT("SIG_CARBON"), 0) }));
		if (!TestTrue(TEXT("carbon stream succeeds"), Outcome.Result == EModelCallResult::Success)) return false;
		const FString Wire = KismetAIFixtureTransport::Condensed(Request(GoogleConfig(), WithResults(Outcome.AssistantMessage)));
		TestFalse(TEXT("another model's signature is not replayed"), Wire.Contains(TEXT("SIG_CARBON")));
		TestTrue(TEXT("skip value instead"), Wire.Contains(FOpenAIChatProvider::SkipSignatureValue));
		const FString Same = KismetAIFixtureTransport::Condensed(Request(GoogleConfig(TEXT("gemini-4-carbon")), WithResults(Outcome.AssistantMessage)));
		TestTrue(TEXT("the issuing model still gets it back"), Same.Contains(TEXT("SIG_CARBON")));
	}

	// A custom OpenAI-compatible profile pointed at Google's endpoint needs it too.
	{
		FKismetAIAgentConfig Custom = ConfigFor(TEXT("custom-openai"), GeminiModel);
		Custom.ProviderBaseUrls.Add(TEXT("custom-openai"), TEXT("https://generativelanguage.googleapis.com/v1beta/openai"));
		const FString Wire = KismetAIFixtureTransport::Condensed(Request(Custom, WithResults(UnsignedAssistant())));
		TestTrue(TEXT("custom profile on Google's endpoint gets the skip value"), Wire.Contains(FOpenAIChatProvider::SkipSignatureValue));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeminiSignature_OtherProviders, "KismetAI.OpenAIChat.GeminiSignature.OtherProvidersUnchanged", GeminiSignatureFlags)
bool FGeminiSignature_OtherProviders::RunTest(const FString& Parameters)
{
	const FModelCallOutcome Outcome = Decode(GoogleConfig(),
		GeminiToolStep({ ToolCallChunk(TEXT("call-a"), TEXT("read_blueprint"), TEXT("SIG_GOOGLE_ONLY"), 0) }));
	if (!TestTrue(TEXT("google stream succeeds"), Outcome.Result == EModelCallResult::Success)) return false;
	const TArray<FAgentMessage> Signed = WithResults(Outcome.AssistantMessage);

	// The same history with the provider metadata removed: what a request
	// looked like before signatures were kept.
	TArray<FAgentMessage> Stripped = Signed;
	for (FAgentMessage& Message : Stripped)
	{
		Message.Parts.RemoveAll([](const FAgentContentPart& Part) { return Part.Type == EAgentPartType::ProviderMetadata; });
	}

	// After a model switch, no other provider receives Google's signature or
	// the skip value, and its request is byte-for-byte what it was before.
	const TArray<TPair<FString, FString>> Targets = {
		{ TEXT("openrouter"), TEXT("google/gemini-3.8-flash") },
		{ TEXT("openrouter"), TEXT("openai/gpt-fixture") },
		{ TEXT("custom-openai"), TEXT("local-fixture") },
		{ TEXT("anthropic"), TEXT("claude-sonnet-4-6") },
		{ TEXT("openai"), TEXT("gpt-fixture") },
		{ TEXT("minimax"), TEXT("MiniMax-M3") },
	};
	for (const TPair<FString, FString>& Target : Targets)
	{
		FKismetAIAgentConfig Config = ConfigFor(Target.Key, Target.Value);
		if (Target.Key == TEXT("custom-openai"))
		{
			Config.ProviderBaseUrls.Add(TEXT("custom-openai"), TEXT("http://localhost:8080/v1"));
		}
		const FString Wire = KismetAIFixtureTransport::Condensed(Request(Config, Signed));
		const FString Before = KismetAIFixtureTransport::Condensed(Request(Config, Stripped));
		const FString Label = Target.Key + TEXT(" / ") + Target.Value;
		TestFalse(Label + TEXT(": no Google signature"), Wire.Contains(TEXT("SIG_GOOGLE_ONLY")));
		TestFalse(Label + TEXT(": no skip value"), Wire.Contains(FOpenAIChatProvider::SkipSignatureValue));
		TestFalse(Label + TEXT(": no extra_content"), Wire.Contains(TEXT("extra_content")));
		TestEqual(Label + TEXT(": request unchanged"), Wire, Before);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FGeminiSignature_OpenRouter, "KismetAI.OpenAIChat.GeminiSignature.OpenRouterEncryptedReasoning", GeminiSignatureFlags)
bool FGeminiSignature_OpenRouter::RunTest(const FString& Parameters)
{
	// OpenRouter returns Gemini's signature as reasoning_details of type
	// reasoning.encrypted and asks for it back unchanged on the assistant turn.
	const FString Sse = FString(TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"reasoning\":\"plan\",\"reasoning_details\":[{\"type\":\"reasoning.text\",\"text\":\"plan\",\"index\":0}]}}]}\n\n"))
		+ TEXT("data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_details\":[{\"type\":\"reasoning.encrypted\",\"data\":\"ENC_OPENROUTER\",\"id\":\"tool_call-1\",\"format\":\"google-gemini-v1\",\"index\":0}],")
		+ TEXT("\"tool_calls\":[") + ToolCallChunk(TEXT("tool_call-1"), TEXT("read_blueprint"), FString(), 0) + TEXT("]},\"finish_reason\":\"tool_calls\"}]}\n\n");
	const FKismetAIAgentConfig OpenRouter = ConfigFor(TEXT("openrouter"), TEXT("google/gemini-3.8-flash"));
	const FModelCallOutcome Outcome = Decode(OpenRouter, Sse);
	if (!TestTrue(TEXT("openrouter stream succeeds"), Outcome.Result == EModelCallResult::Success)) return false;

	const TSharedPtr<FJsonObject> Body = Request(OpenRouter, WithResults(Outcome.AssistantMessage));
	const TSharedPtr<FJsonObject> Assistant = Body->GetArrayField(TEXT("messages"))[2]->AsObject();
	const TArray<TSharedPtr<FJsonValue>>* Details = nullptr;
	if (!TestTrue(TEXT("assistant turn carries reasoning_details"), Assistant->TryGetArrayField(TEXT("reasoning_details"), Details))) return false;
	TestEqual(TEXT("only the encrypted entry is replayed"), Details->Num(), 1);
	const TSharedPtr<FJsonObject> Detail = (*Details)[0]->AsObject();
	TestEqual(TEXT("replayed unchanged: data"), Detail->GetStringField(TEXT("data")), FString(TEXT("ENC_OPENROUTER")));
	TestEqual(TEXT("replayed unchanged: id"), Detail->GetStringField(TEXT("id")), FString(TEXT("tool_call-1")));
	TestEqual(TEXT("replayed unchanged: format"), Detail->GetStringField(TEXT("format")), FString(TEXT("google-gemini-v1")));
	TestFalse(TEXT("no Google-endpoint skip value on OpenRouter"),
		KismetAIFixtureTransport::Condensed(Body).Contains(FOpenAIChatProvider::SkipSignatureValue));

	const FString OtherModel = KismetAIFixtureTransport::Condensed(
		Request(ConfigFor(TEXT("openrouter"), TEXT("openai/gpt-fixture")), WithResults(Outcome.AssistantMessage)));
	TestFalse(TEXT("another OpenRouter model does not get it"), OtherModel.Contains(TEXT("ENC_OPENROUTER")));
	const FString Google = KismetAIFixtureTransport::Condensed(Request(GoogleConfig(), WithResults(Outcome.AssistantMessage)));
	TestFalse(TEXT("Google direct does not get it"), Google.Contains(TEXT("ENC_OPENROUTER")));
	return true;
}
