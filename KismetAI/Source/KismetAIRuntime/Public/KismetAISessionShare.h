// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"

class FJsonObject;

// Share sessions: an account that opted in uploads its session journal to
// Kismet after each run (see KismetAIAuth "Share sessions").
//
// The journal on disk is complete and unredacted, because resume needs it. What
// leaves the machine is a redacted copy built here. The consent text in
// Config/ui.html (#login-state-share) describes this pass; change them
// together, and raise RedactionVersion when the rules change.
//
// What the pass does to every record:
//   - the system prompt is removed (it embeds the project's context file);
//     its length and SHA-1 are kept
//   - images are removed, wherever they appear
//   - provider-private blobs are removed: thinking signatures, redacted
//     thinking data, raw message extensions
//   - at the Standard level, results of tools that read source code or logs
//     are replaced by a placeholder naming the tool and the size
//   - every remaining string has secrets, absolute paths, the OS user and
//     computer names, and email addresses replaced by placeholders
//
// What it cannot do: text the model or the user wrote stays, apart from that
// string scrubbing, so a quoted line of source in a reply is still there.
// Asset paths (/Game/...) are kept: they are what makes a session useful.
namespace KismetAISessionShare
{
	// Sent with every upload and stored with it.
	constexpr int32 RedactionVersion = 1;

	// The server refuses a larger compressed journal; such a session is not
	// uploaded (never truncated, which could cut a record in half).
	constexpr int32 MaxCompressedBytes = 3 * 1024 * 1024;

	enum class EContentLevel : uint8
	{
		Standard,   // source and log tool results left out
		Full,       // they are included (not offered in the UI yet)
	};

	// Machine-specific values the string scrubbing removes. Tests pin them;
	// LocalRoots() supplies the real ones.
	struct FRedactionRoots
	{
		FString ProjectDir;
		FString HomeDir;
		FString UserName;
		FString ComputerName;
	};
	KISMETAIRUNTIME_API FRedactionRoots LocalRoots();

	// Scrubs one string: secrets, paths, names and emails become placeholders.
	KISMETAIRUNTIME_API FString RedactText(const FString& Text, const FRedactionRoots& Roots);

	// A redacted deep copy of one journal record. Entry is not changed.
	KISMETAIRUNTIME_API TSharedPtr<FJsonObject> RedactEntry(
		const TSharedPtr<FJsonObject>& Entry, const FRedactionRoots& Roots, EContentLevel Level);

	struct FUpload
	{
		FString SessionId;
		TArray<uint8> Gzip;      // redacted journal as gzip-compressed JSONL
		int32 JournalFormat = 0;
		int32 RunCount = 0;
		FString Outcome;
		FString Model;
		FString Provider;
	};

	// Reads a session's journal and builds its upload. False, with a reason,
	// when there is nothing to send (no journal, or it is too large).
	KISMETAIRUNTIME_API bool BuildUpload(const FString& SessionId, const FString& Provider,
		const FRedactionRoots& Roots, EContentLevel Level, FUpload& OutUpload, FString& OutSkipReason);

	// The request body's "data" object for POST /api/v1/sessions/share.
	KISMETAIRUNTIME_API TSharedRef<FJsonObject> MakeRequestData(const FUpload& Upload, EContentLevel Level);

	// True only when all hold: sharing is allowed in this project and
	// environment, the user is signed in, and the server has confirmed the
	// account opted in. Unknown state is "no".
	KISMETAIRUNTIME_API bool ShouldShare();

	// Called when a run ends. Does nothing unless ShouldShare(). Otherwise it
	// builds the upload on a background thread and posts it; a failure is
	// logged and not retried (the next run of the session uploads it again,
	// whole). Safe from any thread; never blocks the caller.
	KISMETAIRUNTIME_API void ShareSessionAfterRun(const FString& SessionId, const FString& Provider);
}
