// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"

struct FKismetAIAgentConfig;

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
