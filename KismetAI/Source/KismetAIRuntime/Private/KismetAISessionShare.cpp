// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#include "KismetAISessionShare.h"
#include "KismetAIAuth.h"
#include "KismetAISessionStorage.h"
#include "KismetAITelemetryInternal.h"

#include "Async/Async.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Internationalization/Regex.h"
#include "Misc/Base64.h"
#include "Misc/Compression.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

DEFINE_LOG_CATEGORY_STATIC(LogKismetAISessionShare, Log, All);

// A named namespace: runtime sources are compiled together in release builds,
// where an unnamed one would share these names with every other file.
namespace KismetAISessionSharePrivate
{
	using namespace KismetAISessionShare;

	const TCHAR* const SecretMark = TEXT("<redacted-secret>");

	// Replaces every match of Pattern. Replacement receives the matcher at
	// that match and returns the text to put in its place.
	FString ReplaceMatches(const FString& Text, const FRegexPattern& Pattern,
		TFunctionRef<FString(FRegexMatcher&)> Replacement)
	{
		FRegexMatcher Matcher(Pattern, Text);
		FString Out;
		int32 Cursor = 0;
		while (Matcher.FindNext())
		{
			const int32 Begin = Matcher.GetMatchBeginning();
			const int32 End = Matcher.GetMatchEnding();
			if (End <= Begin || Begin < Cursor) { continue; }
			Out.Append(*Text + Cursor, Begin - Cursor);
			Out.Append(Replacement(Matcher));
			Cursor = End;
		}
		if (Cursor == 0) { return Text; }
		Out.Append(*Text + Cursor, Text.Len() - Cursor);
		return Out;
	}

	FString ReplaceMatches(const FString& Text, const FRegexPattern& Pattern, const TCHAR* With)
	{
		return ReplaceMatches(Text, Pattern, [With](FRegexMatcher&) { return FString(With); });
	}

	struct FPatterns
	{
		// A PEM private key, whole.
		FRegexPattern PrivateKey{TEXT("-----BEGIN [A-Z ]*PRIVATE KEY-----[\\s\\S]*?-----END [A-Z ]*PRIVATE KEY-----")};
		// Tokens recognisable by their prefix: provider keys (sk-, sk-ant-),
		// GitHub, Slack, AWS access key ids, Google API keys, JSON Web Tokens.
		FRegexPattern PrefixedToken{TEXT(
			"\\b(?:(?:sk|pk|rk)-[A-Za-z0-9_\\-]{16,}"
			"|gh[pousr]_[A-Za-z0-9]{20,}"
			"|github_pat_[A-Za-z0-9_]{20,}"
			"|xox[abprs]-[A-Za-z0-9\\-]{10,}"
			"|AKIA[0-9A-Z]{16}"
			"|AIza[0-9A-Za-z_\\-]{30,}"
			"|eyJ[A-Za-z0-9_\\-]{8,}\\.[A-Za-z0-9_\\-]{8,}\\.[A-Za-z0-9_\\-]{8,})")};
		FRegexPattern Bearer{TEXT("(?i)\\b(bearer\\s+)[A-Za-z0-9._~+/\\-]{16,}=*")};
		// name = value / "name": "value" where the name says it is a secret.
		// Group 1 is kept; the value is replaced.
		FRegexPattern NamedSecret{TEXT(
			"(?i)((?:api[_\\-]?key|x-api-key|secret|password|passwd|access[_\\-]?token|auth[_\\-]?token"
			"|refresh[_\\-]?token|client[_\\-]?secret|authorization)"
			"[\\\\\"']{0,3}\\s*[:=]\\s*[\\\\\"']{0,3})"
			"(?!<redacted)([^\\s\\\\\"',;&<>]{8,})")};
		FRegexPattern Email{TEXT("[A-Za-z0-9._%+\\-]+@[A-Za-z0-9\\-]+(?:\\.[A-Za-z0-9\\-]+)*\\.[A-Za-z]{2,}")};

		// Home folders. A journal string can hold JSON-encoded text, where a
		// Windows separator is written as two backslashes.
		FRegexPattern Traversal{TEXT("(?:\\.\\./){2,}[^/\\s\\\\\"]+")};
		FRegexPattern UnixHome{TEXT("/(Users|home)/[^/\\s\\\\\"']+")};
		FRegexPattern WindowsHome{TEXT("[A-Za-z]:(?:\\\\\\\\|\\\\|/)Users(?:\\\\\\\\|\\\\|/)[^\\\\/\\s\"']+")};
		// Per-user temp folders on macOS carry a hash of the account.
		FRegexPattern MacTemp{TEXT("/(?:private/)?var/folders/[^/\\s\\\\\"']+/[^/\\s\\\\\"']+")};
	};

	const FPatterns& Patterns()
	{
		static const FPatterns Instance;
		return Instance;
	}

	// Replaces Root (a directory) with Mark, in each spelling it can take
	// inside a journal string.
	void ReplaceRoot(FString& Text, FString Root, const TCHAR* Mark)
	{
		FPaths::NormalizeDirectoryName(Root);
		if (Root.Len() < 3) { return; }   // "/" or "C:" would match everything
		Text.ReplaceInline(*Root, Mark, ESearchCase::IgnoreCase);
		const FString Backslashed = Root.Replace(TEXT("/"), TEXT("\\"));
		if (Backslashed != Root)
		{
			Text.ReplaceInline(*Backslashed.Replace(TEXT("\\"), TEXT("\\\\")), Mark, ESearchCase::IgnoreCase);
			Text.ReplaceInline(*Backslashed, Mark, ESearchCase::IgnoreCase);
		}
	}

	bool IsWordChar(TCHAR C)
	{
		return FChar::IsAlnum(C) || C == TEXT('_');
	}

	// Replaces whole-word occurrences of Name. Short names are left alone: a
	// two-letter account name would match ordinary text.
	void ReplaceWord(FString& Text, const FString& Name, const TCHAR* Mark)
	{
		if (Name.Len() < 4) { return; }
		FString Out;
		int32 Cursor = 0;
		int32 At = 0;
		while ((At = Text.Find(Name, ESearchCase::IgnoreCase, ESearchDir::FromStart, Cursor)) != INDEX_NONE)
		{
			const int32 End = At + Name.Len();
			const bool bWord = (At == 0 || !IsWordChar(Text[At - 1])) && (End >= Text.Len() || !IsWordChar(Text[End]));
			Out.Append(*Text + Cursor, At - Cursor);
			if (bWord) { Out.Append(Mark); } else { Out.Append(*Text + At, Name.Len()); }
			Cursor = End;
		}
		if (Cursor == 0) { return; }
		Out.Append(*Text + Cursor, Text.Len() - Cursor);
		Text = MoveTemp(Out);
	}

	bool IsOmittedTool(const FString& ToolName)
	{
		return ToolName == TEXT("read_source") || ToolName == TEXT("read_logs");
	}

	int32 ContentChars(const TSharedPtr<FJsonValue>& Content)
	{
		if (!Content.IsValid()) { return 0; }
		if (Content->Type == EJson::String) { return Content->AsString().Len(); }
		FString Text;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text);
		FJsonSerializer::Serialize(Content, FString(), Writer);
		return Text.Len();
	}

	struct FWalk
	{
		const FRedactionRoots& Roots;
		EContentLevel Level;

		TSharedPtr<FJsonValue> Value(const TSharedPtr<FJsonValue>& In) const
		{
			if (!In.IsValid()) { return In; }
			switch (In->Type)
			{
			case EJson::String:
				return MakeShared<FJsonValueString>(RedactText(In->AsString(), Roots));
			case EJson::Array:
			{
				TArray<TSharedPtr<FJsonValue>> Out;
				for (const TSharedPtr<FJsonValue>& Item : In->AsArray()) { Out.Add(Value(Item)); }
				return MakeShared<FJsonValueArray>(Out);
			}
			case EJson::Object:
				return MakeShared<FJsonValueObject>(Object(In->AsObject()));
			default:
				return In;   // numbers, booleans and null carry no text
			}
		}

		TSharedPtr<FJsonObject> Object(const TSharedPtr<FJsonObject>& In) const
		{
			if (!In.IsValid()) { return In; }
			FString Type;
			In->TryGetStringField(TEXT("type"), Type);
			const TSharedRef<FJsonObject> Out = MakeShared<FJsonObject>();

			// An image block, in a message or inside a tool result.
			if (Type == TEXT("image") || Type == TEXT("input_image") || Type == TEXT("image_url"))
			{
				Out->SetStringField(TEXT("type"), Type);
				Out->SetBoolField(TEXT("omitted"), true);
				return Out;
			}

			for (const TPair<FString, TSharedPtr<FJsonValue>>& Field : In->Values)
			{
				const FString& Key = Field.Key;
				// Raw provider extras: opaque, and may hold encrypted reasoning.
				if (Key == TEXT("message_extensions")) { continue; }
				// Only the provider can read these; they are not content.
				if (Type == TEXT("thinking") && Key == TEXT("signature")) { continue; }
				if (Type == TEXT("redacted_thinking") && Key == TEXT("data")) { continue; }
				if (Type == TEXT("session_start") && Key == TEXT("system_prompt"))
				{
					const FString Prompt = Field.Value.IsValid() ? Field.Value->AsString() : FString();
					const FTCHARToUTF8 Utf8(*Prompt);
					Out->SetNumberField(TEXT("system_prompt_chars"), Prompt.Len());
					Out->SetStringField(TEXT("system_prompt_sha1"),
						FSHA1::HashBuffer(Utf8.Get(), Utf8.Length()).ToString().ToLower());
					continue;
				}
				if (Type == TEXT("user_message") && Key == TEXT("images"))
				{
					const TArray<TSharedPtr<FJsonValue>>* Images = nullptr;
					Out->SetNumberField(TEXT("images_omitted"),
						Field.Value.IsValid() && Field.Value->TryGetArray(Images) && Images ? Images->Num() : 0);
					continue;
				}
				Out->SetField(Key, Value(Field.Value));
			}
			return Out;
		}

		// A tool_call record whose tool reads source or logs: its result
		// bodies are replaced, after the generic pass copied everything else.
		void OmitToolResults(const TSharedPtr<FJsonObject>& Source, const TSharedRef<FJsonObject>& Redacted) const
		{
			FString ToolName;
			if (Level != EContentLevel::Standard
				|| !Source->TryGetStringField(TEXT("tool_name"), ToolName) || !IsOmittedTool(ToolName))
			{
				return;
			}
			const TArray<TSharedPtr<FJsonValue>>* Results = nullptr;
			if (!Source->TryGetArrayField(TEXT("results"), Results) || !Results) { return; }
			TArray<TSharedPtr<FJsonValue>> Out;
			for (const TSharedPtr<FJsonValue>& Item : *Results)
			{
				const TSharedPtr<FJsonObject>* Result = nullptr;
				if (!Item.IsValid() || !Item->TryGetObject(Result) || !Result || !Result->IsValid())
				{
					continue;   // not a result object: nothing safe to keep
				}
				const TSharedRef<FJsonObject> Kept = MakeShared<FJsonObject>();
				for (const TPair<FString, TSharedPtr<FJsonValue>>& Field : (*Result)->Values)
				{
					if (Field.Key == TEXT("content"))
					{
						Kept->SetStringField(TEXT("content"), FString::Printf(
							TEXT("[omitted: %s result, %d characters]"), *ToolName, ContentChars(Field.Value)));
					}
					else
					{
						Kept->SetField(Field.Key, Value(Field.Value));
					}
				}
				Out.Add(MakeShared<FJsonValueObject>(Kept));
			}
			Redacted->SetArrayField(TEXT("results"), Out);
		}
	};

	FString ToLine(const TSharedPtr<FJsonObject>& Object)
	{
		FString Line;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Line);
		FJsonSerializer::Serialize(Object.ToSharedRef(), Writer);
		return Line;
	}

	const TCHAR* LevelName(EContentLevel Level)
	{
		return Level == EContentLevel::Full ? TEXT("full") : TEXT("standard");
	}
}

KismetAISessionShare::FRedactionRoots KismetAISessionShare::LocalRoots()
{
	FRedactionRoots Roots;
	Roots.ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	Roots.HomeDir = FPlatformProcess::UserHomeDir();
	Roots.UserName = FPlatformProcess::UserName();
	Roots.ComputerName = FPlatformProcess::ComputerName();
	return Roots;
}

FString KismetAISessionShare::RedactText(const FString& Text, const FRedactionRoots& Roots)
{
	using namespace KismetAISessionSharePrivate;
	if (Text.IsEmpty()) { return Text; }
	const FPatterns& P = Patterns();

	// Secrets first, so a key is gone before any later rule can split it.
	FString Out = ReplaceMatches(Text, P.PrivateKey, SecretMark);
	Out = ReplaceMatches(Out, P.PrefixedToken, SecretMark);
	Out = ReplaceMatches(Out, P.Bearer, [](FRegexMatcher& M) { return M.GetCaptureGroup(1) + SecretMark; });
	Out = ReplaceMatches(Out, P.NamedSecret, [](FRegexMatcher& M) { return M.GetCaptureGroup(1) + SecretMark; });

	// Known roots, longest first: the project usually sits inside the home.
	if (Roots.ProjectDir.Len() >= Roots.HomeDir.Len())
	{
		ReplaceRoot(Out, Roots.ProjectDir, TEXT("<ProjectDir>"));
		ReplaceRoot(Out, Roots.HomeDir, TEXT("<Home>"));
	}
	else
	{
		ReplaceRoot(Out, Roots.HomeDir, TEXT("<Home>"));
		ReplaceRoot(Out, Roots.ProjectDir, TEXT("<ProjectDir>"));
	}
	// Any other account's home, and the forms a known root can hide in.
	Out = ReplaceMatches(Out, P.MacTemp, TEXT("<Temp>"));
	Out = ReplaceMatches(Out, P.Traversal, TEXT("<Home>"));
	// Windows before Unix: "D:/Users/x" would otherwise keep its drive letter.
	Out = ReplaceMatches(Out, P.WindowsHome, TEXT("<Home>"));
	Out = ReplaceMatches(Out, P.UnixHome, TEXT("<Home>"));

	Out = ReplaceMatches(Out, P.Email, TEXT("<email>"));
	ReplaceWord(Out, Roots.UserName, TEXT("<user>"));
	ReplaceWord(Out, Roots.ComputerName, TEXT("<host>"));
	return Out;
}

TSharedPtr<FJsonObject> KismetAISessionShare::RedactEntry(
	const TSharedPtr<FJsonObject>& Entry, const FRedactionRoots& Roots, EContentLevel Level)
{
	using namespace KismetAISessionSharePrivate;
	if (!Entry.IsValid()) { return nullptr; }
	const FWalk Walk{Roots, Level};
	const TSharedPtr<FJsonObject> Redacted = Walk.Object(Entry);
	Walk.OmitToolResults(Entry, Redacted.ToSharedRef());
	return Redacted;
}

bool KismetAISessionShare::BuildUpload(const FString& SessionId, const FString& Provider,
	const FRedactionRoots& Roots, EContentLevel Level, FUpload& OutUpload, FString& OutSkipReason)
{
	using namespace KismetAISessionSharePrivate;
	const TArray<TSharedPtr<FJsonObject>> Entries = FKismetAISessionStorage::LoadAllEntries(SessionId);
	if (Entries.IsEmpty())
	{
		OutSkipReason = TEXT("no_journal");
		return false;
	}

	OutUpload = FUpload();
	OutUpload.SessionId = SessionId;
	OutUpload.Provider = Provider;

	// A first line that says how the rest was produced, so a stored file can
	// be read without its database row.
	const TSharedRef<FJsonObject> Header = MakeShared<FJsonObject>();
	Header->SetStringField(TEXT("type"), TEXT("share_header"));
	Header->SetStringField(TEXT("session_id"), SessionId);
	Header->SetNumberField(TEXT("redaction_version"), RedactionVersion);
	Header->SetStringField(TEXT("content_level"), LevelName(Level));
	if (!Provider.IsEmpty()) { Header->SetStringField(TEXT("provider"), Provider); }

	FString Text = ToLine(Header) + TEXT("\n");
	TSet<FString> RunIds;
	for (const TSharedPtr<FJsonObject>& Entry : Entries)
	{
		if (!Entry.IsValid()) { continue; }
		FString Type;
		Entry->TryGetStringField(TEXT("type"), Type);
		if (Type == TEXT("session_start"))
		{
			double Version = 0;
			if (Entry->TryGetNumberField(TEXT("v"), Version)) { OutUpload.JournalFormat = static_cast<int32>(Version); }
			Entry->TryGetStringField(TEXT("model"), OutUpload.Model);
		}
		else if (Type == TEXT("session_meta"))
		{
			FString Model;
			if (Entry->TryGetStringField(TEXT("model"), Model) && !Model.IsEmpty()) { OutUpload.Model = Model; }
		}
		else if (Type == TEXT("done") || Type == TEXT("error"))
		{
			// Only a run's terminal record has an outcome; other errors do not.
			FString Outcome;
			FString RunId;
			if (Entry->TryGetStringField(TEXT("outcome"), Outcome) && !Outcome.IsEmpty())
			{
				OutUpload.Outcome = Outcome;
				if (Entry->TryGetStringField(TEXT("run_id"), RunId) && !RunId.IsEmpty()) { RunIds.Add(RunId); }
			}
		}
		Text += ToLine(RedactEntry(Entry, Roots, Level)) + TEXT("\n");
	}
	OutUpload.RunCount = RunIds.Num();

	const FTCHARToUTF8 Utf8(*Text);
	int32 CompressedSize = FCompression::CompressMemoryBound(NAME_Gzip, Utf8.Length());
	OutUpload.Gzip.SetNumUninitialized(CompressedSize);
	if (!FCompression::CompressMemory(NAME_Gzip, OutUpload.Gzip.GetData(), CompressedSize, Utf8.Get(), Utf8.Length()))
	{
		OutSkipReason = TEXT("compression_failed");
		return false;
	}
	OutUpload.Gzip.SetNum(CompressedSize, EAllowShrinking::No);
	if (CompressedSize > MaxCompressedBytes)
	{
		OutSkipReason = TEXT("too_large");
		return false;
	}
	return true;
}

TSharedRef<FJsonObject> KismetAISessionShare::MakeRequestData(const FUpload& Upload, EContentLevel Level)
{
	using namespace KismetAISessionSharePrivate;
	// The server accepts short identifiers only in these fields; anything
	// else is left out, which it also accepts.
	const auto SetLabel = [](const TSharedRef<FJsonObject>& Object, const TCHAR* Key, const FString& Value)
	{
		if (Value.IsEmpty() || Value.Len() > 128) { return; }
		for (const TCHAR C : Value)
		{
			if (!FChar::IsAlnum(C) && !FString(TEXT(" ._:/@+-")).Contains(FString::Chr(C))) { return; }
		}
		Object->SetStringField(Key, Value);
	};

	const TSharedRef<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("session_id"), Upload.SessionId);
	Data->SetStringField(TEXT("content_level"), LevelName(Level));
	Data->SetNumberField(TEXT("redaction_version"), RedactionVersion);
	if (Upload.JournalFormat > 0) { Data->SetNumberField(TEXT("journal_format"), Upload.JournalFormat); }
	Data->SetNumberField(TEXT("run_count"), Upload.RunCount);
	SetLabel(Data, TEXT("outcome"), Upload.Outcome);
	SetLabel(Data, TEXT("model"), Upload.Model);
	SetLabel(Data, TEXT("provider"), Upload.Provider);
	Data->SetStringField(TEXT("journal_gzip_base64"), FBase64::Encode(Upload.Gzip));
	return Data;
}

bool KismetAISessionShare::ShouldShare()
{
	return KismetAIAuth::IsShareSessionsAllowedHere()
		&& KismetAIAuth::HasSession()
		&& KismetAIAuth::IsShareSessionsStateKnown()
		&& KismetAIAuth::IsShareSessionsOptedIn();
}

void KismetAISessionShare::ShareSessionAfterRun(const FString& SessionId, const FString& Provider)
{
	if (SessionId.IsEmpty() || IsEngineExitRequested() || !ShouldShare())
	{
		return;
	}

	// The roots read engine paths; take them here, then leave the caller.
	const FRedactionRoots Roots = LocalRoots();
	Async(EAsyncExecution::ThreadPool, [SessionId, Provider, Roots]()
	{
		const EContentLevel Level = EContentLevel::Standard;
		FUpload Upload;
		FString SkipReason;
		if (!BuildUpload(SessionId, Provider, Roots, Level, Upload, SkipReason))
		{
			UE_LOG(LogKismetAISessionShare, Log, TEXT("Session %s not shared: %s"), *SessionId, *SkipReason);
			return;
		}
		const TSharedRef<FJsonObject> Data = MakeRequestData(Upload, Level);

		AsyncTask(ENamedThreads::GameThread, [SessionId, Data]()
		{
			// Consent may have been withdrawn, or the editor may be closing,
			// since the run ended.
			FKismetAIAuthSession Session;
			if (IsEngineExitRequested() || !ShouldShare() || !KismetAIAuth::LoadSession(Session))
			{
				return;
			}
			FString Body;
			const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
				TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Body);
			FJsonSerializer::Serialize(KismetAITelemetryInternal::MakeEnvelope(Data), Writer);

			FString Url = KismetAIAuth::GetBackendUrl();
			Url.RemoveFromEnd(TEXT("/"));
			Url += TEXT("/api/v1/sessions/share");

			const TSharedRef<IHttpRequest> Req = FHttpModule::Get().CreateRequest();
			Req->SetVerb(TEXT("POST"));
			Req->SetURL(Url);
			Req->SetHeader(TEXT("Authorization"), FString::Printf(TEXT("Bearer %s"), *Session.Token));
			Req->SetHeader(TEXT("Content-Type"), TEXT("application/json"));
			Req->SetHeader(TEXT("Accept"), TEXT("application/json"));
			Req->SetTimeout(60.0f);
			Req->SetContentAsString(Body);
			KismetAITelemetryInternal::ApplyVercelBypass(Req);
			Req->OnProcessRequestComplete().BindLambda(
				[SessionId](FHttpRequestPtr, FHttpResponsePtr Resp, bool bOk)
				{
					const int32 Code = bOk && Resp.IsValid() ? Resp->GetResponseCode() : 0;
					if (Code >= 200 && Code < 300)
					{
						UE_LOG(LogKismetAISessionShare, Log, TEXT("Session %s shared"), *SessionId);
					}
					else
					{
						UE_LOG(LogKismetAISessionShare, Warning,
							TEXT("Session %s was not shared (http=%d); it is sent again after its next run"), *SessionId, Code);
					}
				});
			Req->ProcessRequest();
		});
	});
}
