// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"

struct FKismetAIAgentConfig;
class FJsonObject;

// Internals of KismetAITelemetry that need to be reachable from automation
// tests without becoming part of the public plugin API. Tests in
// Private/Tests/ can #include this directly; external modules cannot, because
// the header lives in Private/.
//
// Anything declared here MUST also be defined in KismetAITelemetry.cpp.

namespace KismetAITelemetryInternal
{
	enum class ECategory : uint8 { Always, Runs, ToolCalls, Errors, Crashes };

	// Map an event.type string to the telemetry category that gates it.
	// Mirrors categoryFor() in app/api/v1/telemetry/events/route.ts —
	// keep in sync. The activation events panel_opened, provider_configured
	// and run_blocked are usage telemetry: Runs, never Always.
	ECategory CategoryForEventType(const FString& Type);

	// Profile ids that the config change from Before to After configured
	// (see KismetAITelemetry::ReportProviderConfigChange). No dedupe.
	TArray<FString> ConfiguredProviders(const FKismetAIAgentConfig& Before, const FKismetAIAgentConfig& After);

	// The stop_reason a run_end sends. SafeProjection drops any value outside
	// its closed lists, so a failed run must not send a raw error type:
	//   - a failed run ended by a model call sends that call's api_error reason
	//     (off-list becomes "unknown");
	//   - any other reason SafeProjection keeps is sent unchanged;
	//   - anything else is normalized by KismetAIApiFailure::ReasonForError,
	//     which gives a known reason or "unknown".
	FString RunEndStopReason(const FString& Status, const FString& StopReason, const FString& ModelCallReason);

	// True the first time Key is claimed in this process. Backs the
	// once-per-editor-session activation events.
	bool ClaimOnce(const FString& Key);

	// ─── Open-run ledger ──────────────────────────────────────────────────
	// A run whose runs/start reached the backend stays 'running' there until
	// runs/end arrives. That end is lost when the editor quits mid-run (the
	// network is skipped during engine exit), crashes, or the request fails.
	// Each such run keeps a small file, <client_run_id>.json, holding the
	// owning process id and, once known, the runs/end body. The next editor
	// start sends what was left: the recorded end, or 'abandoned' with
	// stop_reason 'interrupted' at the file's last-touched time.

	// KISMET_TELEMETRY_OPEN_RUNS_DIR, else <Project>/Saved/KismetAI/telemetry/open-runs.
	FString OpenRunsDirectory();

	// Records that ClientRunId's start was sent by process Pid.
	void RecordOpenRun(const FString& ClientRunId, uint32 Pid);

	// Marks the run as still active (moves its last-activity time to now).
	void TouchOpenRun(const FString& ClientRunId);

	// Stores the runs/end body for replay; false when the run has no record.
	bool RecordOpenRunEnd(const FString& ClientRunId, const TSharedPtr<FJsonObject>& EndBody);

	// After a runs/end POST: a 2xx or 4xx answer settles the run (the record is
	// removed); no answer, 429 or 5xx keeps it for the next start.
	void SettleOpenRun(const FString& ClientRunId, int32 HttpCode);

	// The runs/end body to replay for the record at Path, or null when it is
	// not this start's to send: owned by this process or by another live
	// process (IsAlive), unreadable, or older than 7 days (then removed).
	TSharedPtr<FJsonObject> ReplayBodyFor(const FString& Path, uint32 CurrentPid, TFunctionRef<bool(uint32)> IsAlive);

	// Parametric sanitizer for diagnostic strings. Replaces:
	//   - ProjectDir prefix              -> <ProjectDir>/
	//   - HomeDir prefix                 -> <Home>/
	//   - (../)+(Users|home)/<name>      -> <Home>
	//   - /Users/<name>, /home/<name>    -> <Home>
	//   - [A-Z]:\Users\<name>            -> <Home>
	// Tests pin ProjectDir and HomeDir to known values for determinism. The
	// in-process wrapper SanitizeForTelemetry() supplies the real engine roots.
	FString SanitizeForTelemetryWithRoots(
		FString Msg,
		const FString& ProjectDir,
		const FString& HomeDir);
}
