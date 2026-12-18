// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "KismetAITelemetry.h"
#include "CoreMinimal.h"

struct FKismetAIAgentConfig;
class FJsonObject;
class IHttpRequest;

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
	// and run_blocked, and the update funnel (update_* and
	// plugin_version_changed), are usage telemetry: Runs, never Always.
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

	// Update funnel vocabulary. ReportUpdateStep sends only these steps and
	// sources; SafeProjection keeps the same values.
	bool IsUpdateStep(const FString& Step);
	bool IsUpdateSource(const FString& Source);

	// What ObservePluginVersion saw at startup. bChanged is false the first
	// time a project runs this code (no state yet) and when the version is the
	// same as last time. Outcome is "upgraded" or "downgraded"; Source is
	// "self_update" when the in-panel installer recorded that exact version
	// as pending, otherwise "external" (download page, Fab, a copy by hand).
	struct FPluginVersionChange
	{
		bool bChanged = false;
		FString PreviousVersion;
		FString Outcome;
		FString Source;
	};

	// Read the version state at StatePath, compare it with CurrentVersion and
	// store CurrentVersion. A pending self-update is cleared once the running
	// version reaches or passes it, and kept while it has not (installed but
	// the editor not restarted yet).
	FPluginVersionChange ObservePluginVersion(const FString& StatePath, const FString& CurrentVersion);

	// Record at StatePath that the in-panel installer applied TargetVersion.
	void RecordPendingUpdate(const FString& StatePath, const FString& TargetVersion);

	// <Project>/Saved/KismetAI/plugin-version.json. Per project, because each
	// project can carry its own copy of the plugin.
	FString PluginVersionStatePath();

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

	// Records that ClientRunId's start was sent by process Pid. RunIdentity is
	// the run's model, model_id_source and plugin_version; an 'abandoned' end
	// built from this record repeats them.
	void RecordOpenRun(const FString& ClientRunId, uint32 Pid, const TSharedPtr<FJsonObject>& RunIdentity = nullptr);

	// The model, model_id_source and plugin_version fields of a run body.
	// Empty values are left out.
	void SetRunIdentity(const TSharedRef<FJsonObject>& Body, const FString& Model, const FString& ModelIdSource, const FString& PluginVersion);

	// The runs/end request body for P.
	TSharedRef<FJsonObject> BuildRunEndBody(const KismetAITelemetry::FRunEndPayload& P);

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

	// The outer object every POST to the Kismet backend is wrapped in:
	// {machine_id, plugin_version, os, ue_version, data}.
	TSharedRef<FJsonObject> MakeEnvelope(const TSharedPtr<FJsonObject>& Data);

	// Adds the deployment-protection header used against preview backends.
	void ApplyVercelBypass(const TSharedRef<IHttpRequest>& Request);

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
