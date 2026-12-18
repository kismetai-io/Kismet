// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAIAuth.h"
#include "KismetAISessionShare.h"
#include "KismetAISessionStorage.h"
#include "KismetAISettings.h"
#include "ScopedTempHome.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/AutomationTest.h"
#include "Misc/Base64.h"
#include "Misc/Compression.h"
#include "Misc/ScopeExit.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

// A shared session leaves the machine, so what the redaction pass removes is
// the contract with the user who opted in. These tests plant values that must
// never be uploaded and check the built upload for them, and check that the
// content that makes a session useful survives.

// A named namespace: these files are compiled together, and an unnamed one
// would share its helper names with every other test.
namespace KismetAISessionShareTest
{
	using namespace KismetAISessionShare;

	constexpr auto ShareTestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	FRedactionRoots TestRoots()
	{
		FRedactionRoots Roots;
		Roots.ProjectDir = TEXT("/Users/morgan/Projects/SpaceGame/");
		Roots.HomeDir = TEXT("/Users/morgan");
		Roots.UserName = TEXT("morgan");
		Roots.ComputerName = TEXT("Morgans-MacBook");
		return Roots;
	}

	TSharedPtr<FJsonObject> Parse(const FString& Json)
	{
		TSharedPtr<FJsonObject> Object;
		FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Object);
		return Object;
	}

	FString ToText(const TSharedPtr<FJsonObject>& Object)
	{
		FString Text;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text);
		FJsonSerializer::Serialize(Object.ToSharedRef(), Writer);
		return Text;
	}

	// Inflates a gzip buffer; its last four bytes hold the original size.
	bool Gunzip(const TArray<uint8>& Gzip, FString& OutText)
	{
		if (Gzip.Num() < 18 || Gzip[0] != 0x1f || Gzip[1] != 0x8b) { return false; }
		const int32 N = Gzip.Num();
		const int32 Size = Gzip[N - 4] | (Gzip[N - 3] << 8) | (Gzip[N - 2] << 16) | (Gzip[N - 1] << 24);
		TArray<uint8> Raw;
		Raw.SetNumUninitialized(Size + 1);
		if (!FCompression::UncompressMemory(NAME_Gzip, Raw.GetData(), Size, Gzip.GetData(), N)) { return false; }
		Raw[Size] = 0;
		OutText = FString(UTF8_TO_TCHAR(reinterpret_cast<const char*>(Raw.GetData())));
		return true;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSessionShareRedactText, "KismetAI.SessionShare.TextScrubbing", KismetAISessionShareTest::ShareTestFlags)
bool FSessionShareRedactText::RunTest(const FString&)
{
	using namespace KismetAISessionShare;
	using namespace KismetAISessionShareTest;
	const FRedactionRoots Roots = TestRoots();

	// Each secret is gone, and the text around it stays readable. These are
	// made-up values; some are written as adjacent literals so the repository's
	// secret scanner does not read the fixture itself as a leaked key.
	struct FCase { const TCHAR* In; const TCHAR* MustNotContain; const TCHAR* MustContain; };
	const FCase Secrets[] = {
		{ TEXT("key sk-ant-api03-AbCdEfGhIjKlMnOpQrStUvWx is set"), TEXT("AbCdEfGh"), TEXT("key <redacted-secret> is set") },
		{ TEXT("OPENAI=sk-proj-0123456789abcdefghijkl"), TEXT("0123456789abcdef"), TEXT("<redacted-secret>") },
		{ TEXT("token ghp_0123456789abcdefghijABCDEFGHIJ0123 ok"), TEXT("ghp_0123"), TEXT("<redacted-secret> ok") },
		{ TEXT("github_pat_11ABCDEFG0123456789_abcdefghij"), TEXT("11ABCDEFG"), TEXT("<redacted-secret>") },
		{ TEXT("slack xoxb-123456789012-abcdefghijkl"), TEXT("123456789012"), TEXT("slack <redacted-secret>") },
		{ TEXT("aws AKIAIOSFODNN7EXAMPLE here"), TEXT("AKIAIOSFODNN7EXAMPLE"), TEXT("aws <redacted-secret> here") },
		{ TEXT("google AI") TEXT("zaSyA0123456789abcdefghijklmnopqrstuv"), TEXT("SyA0123456789"), TEXT("google <redacted-secret>") },
		{ TEXT("jwt ey") TEXT("JhbGciOiJIUzI1NiJ9.ey") TEXT("JzdWIiOiIxMjM0NTY3ODkwIn0.SflKxwRJSMeKKF2QT4fwpMeJf36POk6yJV"), TEXT("eyJhbGci"), TEXT("jwt <redacted-secret>") },
		{ TEXT("Authorization: Bearer abcdef0123456789abcdef0123456789"), TEXT("abcdef0123456789"), TEXT("<redacted-secret>") },
		{ TEXT("curl -H 'x-api-k") TEXT("ey: 9f8e7d6c") TEXT("5b4a39281706'"), TEXT("9f8e7d6c5b4a"), TEXT("x-api-key: <redacted-secret>") },
		{ TEXT("{\"api_key\":\"hunter2-hunter2-hunter2\",\"n\":1}"), TEXT("hunter2"), TEXT("\"api_key\":\"<redacted-secret>\",\"n\":1") },
		{ TEXT("DB_PASSWORD=correct-horse-battery"), TEXT("correct-horse"), TEXT("DB_PASSWORD=<redacted-secret>") },
		{ TEXT("client_secret = 'zzTopSecretValue99'"), TEXT("zzTopSecretValue99"), TEXT("client_secret = '<redacted-secret>'") },
		{ TEXT("a\n-----BEGIN RSA PRIV") TEXT("ATE KEY-----\nMIIEpAIBAAKCAQEA\nabc\n-----END RSA PRIV") TEXT("ATE KEY-----\nb"), TEXT("MIIEpAIBAAKCAQEA"), TEXT("a\n<redacted-secret>\nb") },
	};
	for (const FCase& Case : Secrets)
	{
		const FString Out = RedactText(Case.In, Roots);
		TestFalse(FString::Printf(TEXT("secret removed from: %s"), Case.In), Out.Contains(Case.MustNotContain, ESearchCase::CaseSensitive));
		TestTrue(FString::Printf(TEXT("context kept in: %s -> %s"), Case.In, *Out), Out.Contains(Case.MustContain, ESearchCase::CaseSensitive));
	}

	// Paths and names.
	struct FExact { const TCHAR* In; const TCHAR* Out; };
	const FExact Paths[] = {
		{ TEXT("open /Users/morgan/Projects/SpaceGame/Source/Ship.cpp"), TEXT("open <ProjectDir>/Source/Ship.cpp") },
		{ TEXT("log at /Users/morgan/Library/Logs/x.log"), TEXT("log at <Home>/Library/Logs/x.log") },
		{ TEXT("their copy /Users/alex/Game/Ship.cpp"), TEXT("their copy <Home>/Game/Ship.cpp") },
		{ TEXT("linux /home/sam/dev/a.h"), TEXT("linux <Home>/dev/a.h") },
		{ TEXT("win C:\\Users\\Pat\\Documents\\a.uasset"), TEXT("win <Home>\\Documents\\a.uasset") },
		{ TEXT("json C:\\\\Users\\\\Pat\\\\Documents"), TEXT("json <Home>\\\\Documents") },
		{ TEXT("win D:/Users/Pat/a"), TEXT("win <Home>/a") },
		{ TEXT("rel ../../../../morgan/Projects/x"), TEXT("rel <Home>/Projects/x") },
		{ TEXT("tmp /var/folders/56/yz7gkz4d3ng8/T/kismet/a"), TEXT("tmp <Temp>/T/kismet/a") },
		{ TEXT("tmp /private/var/folders/56/yz7gkz4d3ng8/T/a"), TEXT("tmp <Temp>/T/a") },
		{ TEXT("mail morgan.lee+ue@studio.example.com please"), TEXT("mail <email> please") },
		{ TEXT("LogInit: User: morgan on Morgans-MacBook"), TEXT("LogInit: User: <user> on <host>") },
	};
	for (const FExact& Case : Paths)
	{
		TestEqual(FString::Printf(TEXT("scrub: %s"), Case.In), RedactText(Case.In, Roots), FString(Case.Out));
	}

	// What makes a session useful is left exactly as it was.
	const TCHAR* Unchanged[] = {
		TEXT("/Game/Blueprints/BP_Door.BP_Door"),
		TEXT("Begin Object Class=/Script/BlueprintGraph.K2Node_CallFunction Name=\"K2Node_CallFunction_0\""),
		TEXT("CustomProperties Pin (PinId=LINK_EXEC,PinName=\"Password\",PinType.PinCategory=\"string\")"),
		TEXT("FunctionReference=(MemberParent=\"/Script/Engine.KismetSystemLibrary\",MemberName=\"PrintString\")"),
		TEXT("Add a Branch after BeginPlay and print Hello when bIsOpen is true."),
		TEXT("the organisation and the morganatic clause"),   // "morgan" inside other words
		TEXT("relative ../Content/Maps is fine"),
		TEXT("node id 8f3a1c2e-77aa-4b10-9d0e-2c5b6a7d8e9f"),
		TEXT(""),
	};
	for (const TCHAR* Text : Unchanged)
	{
		TestEqual(FString::Printf(TEXT("unchanged: %s"), Text), RedactText(Text, Roots), FString(Text));
	}

	// A short account name is not replaced as a bare word: it would hit prose.
	FRedactionRoots Short = Roots;
	Short.UserName = TEXT("al");
	Short.HomeDir = TEXT("/Users/al");
	TestEqual(TEXT("short name left in prose"), RedactText(TEXT("al fresco"), Short), FString(TEXT("al fresco")));
	TestEqual(TEXT("short name still removed from its home path"),
		RedactText(TEXT("/Users/al/x"), Short), FString(TEXT("<Home>/x")));

	// Empty roots must not turn every slash into a placeholder.
	TestEqual(TEXT("empty roots are ignored"),
		RedactText(TEXT("/Game/Maps/Main"), FRedactionRoots()), FString(TEXT("/Game/Maps/Main")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSessionShareRedactEntry, "KismetAI.SessionShare.RecordRedaction", KismetAISessionShareTest::ShareTestFlags)
bool FSessionShareRedactEntry::RunTest(const FString&)
{
	using namespace KismetAISessionShare;
	using namespace KismetAISessionShareTest;
	const FRedactionRoots Roots = TestRoots();

	// session_start: the system prompt goes, its fingerprint stays.
	{
		const TSharedPtr<FJsonObject> In = Parse(TEXT(
			"{\"type\":\"session_start\",\"v\":1,\"model\":\"claude-x\",\"system_prompt\":\"CANARY-PROMPT studio rules\",\"tools\":[\"read_blueprint\"]}"));
		const TSharedPtr<FJsonObject> Out = RedactEntry(In, Roots, EContentLevel::Standard);
		TestFalse(TEXT("system prompt removed"), ToText(Out).Contains(TEXT("CANARY-PROMPT")));
		TestFalse(TEXT("no system_prompt field"), Out->HasField(TEXT("system_prompt")));
		TestEqual(TEXT("prompt length kept"), static_cast<int32>(Out->GetNumberField(TEXT("system_prompt_chars"))), 26);
		TestEqual(TEXT("prompt hash is 40 hex characters"), Out->GetStringField(TEXT("system_prompt_sha1")).Len(), 40);
		TestEqual(TEXT("model kept"), Out->GetStringField(TEXT("model")), FString(TEXT("claude-x")));
		TestEqual(TEXT("tools kept"), Out->GetArrayField(TEXT("tools")).Num(), 1);
		TestTrue(TEXT("the record passed in is not changed"), In->HasField(TEXT("system_prompt")));
	}

	// user_message: images go, the prompt stays (scrubbed).
	{
		const TSharedPtr<FJsonObject> Out = RedactEntry(Parse(TEXT(
			"{\"type\":\"user_message\",\"content\":\"Fix /Game/BP_Door, see /Users/morgan/notes.txt\","
			"\"images\":[{\"media_type\":\"image/png\",\"data\":\"CANARYIMAGE\"},{\"media_type\":\"image/png\",\"data\":\"CANARYIMAGE\"}]}")),
			Roots, EContentLevel::Standard);
		TestFalse(TEXT("image data removed"), ToText(Out).Contains(TEXT("CANARYIMAGE")));
		TestEqual(TEXT("image count kept"), static_cast<int32>(Out->GetNumberField(TEXT("images_omitted"))), 2);
		TestEqual(TEXT("prompt kept and scrubbed"), Out->GetStringField(TEXT("content")),
			FString(TEXT("Fix /Game/BP_Door, see <Home>/notes.txt")));
	}

	// assistant_message: provider-private blobs go, text and tool input stay.
	{
		const TSharedPtr<FJsonObject> Out = RedactEntry(Parse(TEXT(
			"{\"type\":\"assistant_message\",\"message_extensions\":{\"encrypted\":\"CANARY-EXT\"},\"content\":["
			"{\"type\":\"thinking\",\"thinking\":\"plan the branch\",\"signature\":\"CANARY-SIG\"},"
			"{\"type\":\"redacted_thinking\",\"data\":\"CANARY-REDACTED\"},"
			"{\"type\":\"text\",\"text\":\"Adding a Branch.\"},"
			"{\"type\":\"tool_use\",\"id\":\"tu_1\",\"name\":\"insert_node\",\"input\":{\"blueprint\":\"/Game/BP_Door\",\"node\":\"Branch\"}}]}")),
			Roots, EContentLevel::Standard);
		const FString Text = ToText(Out);
		for (const TCHAR* Canary : { TEXT("CANARY-EXT"), TEXT("CANARY-SIG"), TEXT("CANARY-REDACTED") })
		{
			TestFalse(FString::Printf(TEXT("%s removed"), Canary), Text.Contains(Canary));
		}
		for (const TCHAR* Kept : { TEXT("plan the branch"), TEXT("Adding a Branch."), TEXT("\"node\":\"Branch\""), TEXT("/Game/BP_Door"), TEXT("redacted_thinking") })
		{
			TestTrue(FString::Printf(TEXT("%s kept"), Kept), Text.Contains(Kept));
		}
	}

	// Tool results: source and log readers are left out at the Standard level.
	const auto ToolCall = [](const TCHAR* Tool)
	{
		return Parse(FString::Printf(TEXT(
			"{\"type\":\"tool_result_message\",\"record\":\"tool_call\",\"tool_name\":\"%s\",\"status\":\"succeeded\","
			"\"input\":{\"query\":\"OpenDoor\"},\"duration_ms\":12,"
			"\"results\":[{\"type\":\"tool_result\",\"tool_use_id\":\"tu_1\",\"is_error\":false,\"content\":\"CANARY-BODY void OpenDoor();\"}]}"), Tool));
	};
	for (const TCHAR* Tool : { TEXT("read_source"), TEXT("read_logs") })
	{
		const TSharedPtr<FJsonObject> Out = RedactEntry(ToolCall(Tool), Roots, EContentLevel::Standard);
		const TSharedPtr<FJsonObject> Result = Out->GetArrayField(TEXT("results"))[0]->AsObject();
		TestFalse(FString::Printf(TEXT("%s body removed"), Tool), ToText(Out).Contains(TEXT("CANARY-BODY")));
		TestEqual(FString::Printf(TEXT("%s placeholder"), Tool), Result->GetStringField(TEXT("content")),
			FString::Printf(TEXT("[omitted: %s result, 28 characters]"), Tool));
		TestEqual(TEXT("result identity kept"), Result->GetStringField(TEXT("tool_use_id")), FString(TEXT("tu_1")));
		TestEqual(TEXT("call input kept"), Out->GetObjectField(TEXT("input"))->GetStringField(TEXT("query")), FString(TEXT("OpenDoor")));
		TestEqual(TEXT("status kept"), Out->GetStringField(TEXT("status")), FString(TEXT("succeeded")));

		const TSharedPtr<FJsonObject> Full = RedactEntry(ToolCall(Tool), Roots, EContentLevel::Full);
		TestTrue(FString::Printf(TEXT("%s body kept at the Full level"), Tool), ToText(Full).Contains(TEXT("CANARY-BODY")));
	}
	TestTrue(TEXT("a graph read is kept"),
		ToText(RedactEntry(ToolCall(TEXT("read_blueprint")), Roots, EContentLevel::Standard)).Contains(TEXT("CANARY-BODY")));

	// A source result whose content is an array of blocks is left out too.
	{
		const TSharedPtr<FJsonObject> Out = RedactEntry(Parse(TEXT(
			"{\"type\":\"tool_result_message\",\"record\":\"tool_call\",\"tool_name\":\"read_source\","
			"\"results\":[{\"type\":\"tool_result\",\"content\":[{\"type\":\"text\",\"text\":\"CANARY-BODY\"}]}]}")),
			Roots, EContentLevel::Standard);
		TestFalse(TEXT("block content removed"), ToText(Out).Contains(TEXT("CANARY-BODY")));
	}

	// An image inside any tool result is removed, at either level.
	{
		const TSharedPtr<FJsonObject> Out = RedactEntry(Parse(TEXT(
			"{\"type\":\"tool_result_message\",\"record\":\"tool_call\",\"tool_name\":\"read_widget\","
			"\"results\":[{\"type\":\"tool_result\",\"content\":[{\"type\":\"image\",\"source\":{\"data\":\"CANARYIMAGE\"}},{\"type\":\"text\",\"text\":\"widget tree\"}]}]}")),
			Roots, EContentLevel::Full);
		TestFalse(TEXT("nested image removed"), ToText(Out).Contains(TEXT("CANARYIMAGE")));
		TestTrue(TEXT("its text sibling kept"), ToText(Out).Contains(TEXT("widget tree")));
	}

	// Strings are scrubbed at any depth, including failed-attempt text.
	{
		const TSharedPtr<FJsonObject> Out = RedactEntry(Parse(TEXT(
			"{\"type\":\"model_attempt\",\"text\":\"wrote /Users/morgan/a\",\"nested\":{\"list\":[{\"deep\":\"key sk-ant-api03-AbCdEfGhIjKlMnOpQrStUvWx\"}]},\"http_status\":529,\"will_retry\":true}")),
			Roots, EContentLevel::Standard);
		const FString Text = ToText(Out);
		TestFalse(TEXT("deep secret removed"), Text.Contains(TEXT("AbCdEfGh")));
		TestFalse(TEXT("path removed"), Text.Contains(TEXT("/Users/morgan")));
		TestEqual(TEXT("numbers kept"), static_cast<int32>(Out->GetNumberField(TEXT("http_status"))), 529);
		TestTrue(TEXT("booleans kept"), Out->GetBoolField(TEXT("will_retry")));
	}

	TestFalse(TEXT("a null record stays null"), RedactEntry(nullptr, Roots, EContentLevel::Standard).IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSessionShareBuildUpload, "KismetAI.SessionShare.UploadFromJournal", KismetAISessionShareTest::ShareTestFlags)
bool FSessionShareBuildUpload::RunTest(const FString&)
{
	using namespace KismetAISessionShare;
	using namespace KismetAISessionShareTest;
	const FRedactionRoots Roots = TestRoots();
	// The automation sandbox points the journal folder at a temporary directory.
	const FString SessionId = FKismetAISessionStorage::CreateSessionId();
	ON_SCOPE_EXIT { FKismetAISessionStorage::DeleteSession(SessionId); };

	const TCHAR* Records[] = {
		TEXT("{\"type\":\"session_start\",\"v\":1,\"model\":\"claude-first\",\"system_prompt\":\"CANARY-PROMPT\"}"),
		TEXT("{\"type\":\"user_message\",\"content\":\"Open the door. My key is sk-ant-api03-AbCdEfGhIjKlMnOpQrStUvWx\",\"images\":[{\"data\":\"CANARYIMAGE\"}]}"),
		TEXT("{\"type\":\"assistant_message\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"look first\",\"signature\":\"CANARY-SIG\"}]}"),
		TEXT("{\"type\":\"tool_result_message\",\"record\":\"tool_call\",\"tool_name\":\"read_source\",\"results\":[{\"type\":\"tool_result\",\"content\":\"CANARY-SOURCE\"}]}"),
		TEXT("{\"type\":\"tool_result_message\",\"record\":\"tool_call\",\"tool_name\":\"read_blueprint\",\"results\":[{\"type\":\"tool_result\",\"content\":\"KEPT-GRAPH at /Users/morgan/Projects/SpaceGame/Content\"}]}"),
		TEXT("{\"type\":\"error\",\"error_code\":\"overloaded\",\"message\":\"retrying\"}"),
		TEXT("{\"type\":\"done\",\"outcome\":\"Completed\",\"run_id\":\"run-1\",\"status\":\"completed\"}"),
		TEXT("{\"type\":\"user_message\",\"content\":\"Now close it.\"}"),
		TEXT("{\"type\":\"error\",\"outcome\":\"Failed\",\"run_id\":\"run-2\",\"status\":\"failed\",\"error_code\":\"max_steps\"}"),
		TEXT("{\"type\":\"session_meta\",\"session_id\":\"x\",\"model\":\"claude-last\",\"status\":\"failed\"}"),
	};
	for (const TCHAR* Record : Records)
	{
		if (!TestTrue(TEXT("journal record written"), FKismetAISessionStorage::AppendEntry(SessionId, Parse(Record))))
		{
			return false;
		}
	}

	FUpload Upload;
	FString SkipReason;
	if (!TestTrue(TEXT("upload built"), BuildUpload(SessionId, TEXT("anthropic"), Roots, EContentLevel::Standard, Upload, SkipReason)))
	{
		return false;
	}
	TestEqual(TEXT("session id"), Upload.SessionId, SessionId);
	TestEqual(TEXT("journal format"), Upload.JournalFormat, 1);
	TestEqual(TEXT("two runs, counted by their terminal records"), Upload.RunCount, 2);
	TestEqual(TEXT("outcome of the last run"), Upload.Outcome, FString(TEXT("Failed")));
	TestEqual(TEXT("latest model"), Upload.Model, FString(TEXT("claude-last")));
	TestEqual(TEXT("provider"), Upload.Provider, FString(TEXT("anthropic")));
	TestTrue(TEXT("within the size limit"), Upload.Gzip.Num() > 0 && Upload.Gzip.Num() <= MaxCompressedBytes);

	FString Text;
	if (!TestTrue(TEXT("upload is a gzip stream that inflates"), Gunzip(Upload.Gzip, Text)))
	{
		return false;
	}
	for (const TCHAR* Canary : { TEXT("CANARY-PROMPT"), TEXT("CANARYIMAGE"), TEXT("CANARY-SIG"), TEXT("CANARY-SOURCE"),
		TEXT("AbCdEfGh"), TEXT("/Users/morgan"), TEXT("morgan") })
	{
		TestFalse(FString::Printf(TEXT("upload does not contain %s"), Canary), Text.Contains(Canary, ESearchCase::CaseSensitive));
	}
	for (const TCHAR* Kept : { TEXT("Open the door."), TEXT("look first"), TEXT("KEPT-GRAPH at <ProjectDir>/Content"),
		TEXT("[omitted: read_source result, 13 characters]"), TEXT("Now close it.") })
	{
		TestTrue(FString::Printf(TEXT("upload keeps %s"), Kept), Text.Contains(Kept, ESearchCase::CaseSensitive));
	}

	TArray<FString> Lines;
	Text.ParseIntoArrayLines(Lines);
	TestEqual(TEXT("a header line, then one line per record"), Lines.Num(), static_cast<int32>(UE_ARRAY_COUNT(Records)) + 1);
	for (const FString& Line : Lines)
	{
		TestTrue(TEXT("every line is one JSON object"), Parse(Line).IsValid());
	}
	if (Lines.Num() > 0)
	{
		const TSharedPtr<FJsonObject> Header = Parse(Lines[0]);
		if (TestTrue(TEXT("header parses"), Header.IsValid()))
		{
			TestEqual(TEXT("header type"), Header->GetStringField(TEXT("type")), FString(TEXT("share_header")));
			TestEqual(TEXT("header redaction version"), static_cast<int32>(Header->GetNumberField(TEXT("redaction_version"))), RedactionVersion);
			TestEqual(TEXT("header content level"), Header->GetStringField(TEXT("content_level")), FString(TEXT("standard")));
		}
	}

	// The request body the server validates.
	const TSharedRef<FJsonObject> Data = MakeRequestData(Upload, EContentLevel::Standard);
	TestEqual(TEXT("data.session_id"), Data->GetStringField(TEXT("session_id")), SessionId);
	TestEqual(TEXT("data.content_level"), Data->GetStringField(TEXT("content_level")), FString(TEXT("standard")));
	TestEqual(TEXT("data.redaction_version"), static_cast<int32>(Data->GetNumberField(TEXT("redaction_version"))), RedactionVersion);
	TestEqual(TEXT("data.run_count"), static_cast<int32>(Data->GetNumberField(TEXT("run_count"))), 2);
	TestEqual(TEXT("data.model"), Data->GetStringField(TEXT("model")), FString(TEXT("claude-last")));
	TArray<uint8> Decoded;
	TestTrue(TEXT("journal is base64"), FBase64::Decode(Data->GetStringField(TEXT("journal_gzip_base64")), Decoded));
	TestTrue(TEXT("base64 decodes to the same gzip bytes"), Decoded == Upload.Gzip);

	// A label the server would refuse is left out, not sent.
	FUpload Odd = Upload;
	Odd.Model = TEXT("a model\nwith a newline");
	Odd.Outcome = FString::ChrN(200, TEXT('x'));
	const TSharedRef<FJsonObject> OddData = MakeRequestData(Odd, EContentLevel::Standard);
	TestFalse(TEXT("unsafe model left out"), OddData->HasField(TEXT("model")));
	TestFalse(TEXT("over-long outcome left out"), OddData->HasField(TEXT("outcome")));

	// No journal: nothing to send.
	FUpload None;
	TestFalse(TEXT("missing journal builds nothing"),
		BuildUpload(FKismetAISessionStorage::CreateSessionId(), TEXT("anthropic"), Roots, EContentLevel::Standard, None, SkipReason));
	TestEqual(TEXT("reason"), SkipReason, FString(TEXT("no_journal")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSessionShareGate, "KismetAI.SessionShare.OnlyAfterOptIn", KismetAISessionShareTest::ShareTestFlags)
bool FSessionShareGate::RunTest(const FString&)
{
	using namespace KismetAISessionShare;
	using namespace KismetAISessionShareTest;
	FScopedTempHome Home(TEXT("SessionShareGate"));
	UKismetAISettings* Settings = GetMutableDefault<UKismetAISettings>();
	const bool bOriginalAllowed = Settings->bAllowSessionSharing;
	const FString OriginalEnv = FPlatformMisc::GetEnvironmentVariable(TEXT("KISMET_SHARE_SESSIONS_DISABLE"));
	ON_SCOPE_EXIT
	{
		Settings->bAllowSessionSharing = bOriginalAllowed;
		FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_SHARE_SESSIONS_DISABLE"), *OriginalEnv);
		KismetAIAuth::ClearSession();
	};
	Settings->bAllowSessionSharing = true;
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_SHARE_SESSIONS_DISABLE"), TEXT(""));

	const auto ServerSays = [](bool bOptedIn)
	{
		const TSharedRef<FJsonObject> Share = MakeShared<FJsonObject>();
		Share->SetBoolField(TEXT("opted_in"), bOptedIn);
		Share->SetBoolField(TEXT("prompt_answered"), true);
		const TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
		Root->SetObjectField(TEXT("share_sessions"), Share);
		KismetAIAuth::ApplyShareSessionsState(Root);
	};

	KismetAIAuth::ClearSession();
	TestFalse(TEXT("signed out: never"), ShouldShare());

	FKismetAIAuthSession Session;
	Session.Token = TEXT("session-share-test-token");
	KismetAIAuth::SaveSession(Session);
	TestFalse(TEXT("signed in, state unknown: never"), ShouldShare());

	ServerSays(false);
	TestFalse(TEXT("declined: never"), ShouldShare());

	ServerSays(true);
	TestTrue(TEXT("opted in: shared"), ShouldShare());

	Settings->bAllowSessionSharing = false;
	TestFalse(TEXT("opted in, but the project turned sharing off: never"), ShouldShare());
	Settings->bAllowSessionSharing = true;

	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_SHARE_SESSIONS_DISABLE"), TEXT("1"));
	TestFalse(TEXT("opted in, but disabled by the environment: never"), ShouldShare());
	FPlatformMisc::SetEnvironmentVar(TEXT("KISMET_SHARE_SESSIONS_DISABLE"), TEXT(""));
	TestTrue(TEXT("shared again once allowed"), ShouldShare());

	KismetAIAuth::ClearSession();
	TestFalse(TEXT("after sign-out: never"), ShouldShare());
	return true;
}
