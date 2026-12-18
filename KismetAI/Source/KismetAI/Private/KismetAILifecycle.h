// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0
//
// Editor lifecycle for a supervisor that runs outside the editor: is the editor
// ready, save and quit, compile with Live Coding, and the lockfile that says
// where this editor listens. The HTTP routes are in KismetAIModule
// (/api/v1/editor/*); everything here runs on the game thread.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "HttpResultCallback.h"

class UPackage;

enum class EKismetAILiveCodingOutcome : uint8
{
	Pending,    // no result line seen yet
	Patched,
	NoChanges,
	Cancelled,
	Failed,
};

// The part of ILiveCodingModule the route needs, so tests can script it.
class IKismetAILiveCoding
{
public:
	virtual ~IKismetAILiveCoding() = default;
	// False when the platform, build or engine configuration has no Live Coding.
	virtual bool IsAvailable() const = 0;
	// The session is on, so the engine holds UBT's Live Coding mutex.
	virtual bool IsSessionActive() const = 0;
	virtual bool IsCompiling() const = 0;
	// Starts a compile and returns at once. False with a reason when it did not start.
	virtual bool StartCompile(FString& OutError) = 0;
	// LogLiveCoding lines written since StartCompile.
	virtual TArray<FString> GetLog() const = 0;
	// Detach the log capture started by StartCompile.
	virtual void EndCompile() = 0;
	// Compiler and linker error lines of the build that StartCompile ran.
	virtual TArray<FString> GetCompilerErrors() const = 0;
};

namespace KismetAILifecycle
{
	// What a finished compile logged. ILiveCodingModule returns a result only to
	// a caller that blocks the game thread until the compile ends
	// (WaitForCompletion). An asynchronous caller has these lines and nothing
	// else. The strings are the same in UE 5.6 to 5.9.
	EKismetAILiveCodingOutcome ClassifyLiveCodingLog(const TArray<FString>& Lines);

	// The "file(line): error C1234: ..." and "error LNK1234" lines of a UBT log.
	// Empty when the log is not from a Live Coding build.
	TArray<FString> ExtractCompilerErrors(const FString& UbtLog);

	// <Project>/Saved/KismetAI/editor.lock.json
	FString GetLockPath();
	// Writes the lockfile. False when another live editor owns it, or on IO failure.
	bool WriteLock(const FString& Path, uint32 Port);
	// Removes the lockfile if this process wrote it.
	void RemoveLock(const FString& Path);
	// Unattended editors and commandlets are not for a supervisor to adopt.
	bool ShouldWriteLock();
}

class FKismetAILifecycle
{
public:
	FKismetAILifecycle();
	~FKismetAILifecycle();

	struct FReply
	{
		int32 Status = 200;
		FString ErrorCode;
		FString Message;
		TSharedRef<FJsonObject> Data = MakeShared<FJsonObject>();
	};

	// 200 when the asset registry finished its initial scan and tools admit
	// work. 503 EDITOR_NOT_READY with data.waiting_for otherwise.
	FReply Health(uint32 Port) const;

	// Unsaved is "refuse" (default), "save" or "discard". The quit itself runs
	// after the reply had time to leave.
	FReply Quit(const FString& Unsaved);

	// Answers through OnDone when the compile ends, which is later.
	void CompileLiveCoding(TFunction<void(const FReply&)> OnDone);

	bool IsQuitPending() const { return QuitHandle.IsValid(); }

	// Test seams. Unset in production.
	TFunction<void()> QuitForTests;
	TSharedPtr<IKismetAILiveCoding> LiveCodingForTests;
	TFunction<bool()> IsLoadingAssetsForTests;
	// True leaves the package out of the dirty list: other tests leave dirty
	// packages behind, and this one must not save them into the project.
	TFunction<bool(UPackage*)> IgnorePackageForTests;

private:
	TArray<UPackage*> GetDirtyPackages() const;
	IKismetAILiveCoding& LiveCoding() const;
	bool TickCompile(float DeltaTime);
	void FinishCompile(const FReply& Reply);
	void ScheduleQuit();

	TSharedRef<IKismetAILiveCoding> EngineLiveCoding;
	FTSTicker::FDelegateHandle QuitHandle;
	FTSTicker::FDelegateHandle CompileHandle;
	TFunction<void(const FReply&)> CompileDone;
	double CompileStartedAt = 0.0;
	double CompileIdleSince = 0.0;
};
