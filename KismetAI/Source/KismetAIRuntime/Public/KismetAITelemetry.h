// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class FJsonValue;
struct FKismetAIAgentConfig;

// Legacy metadata telemetry compatibility. Every payload is projected through
// KismetAIDiagnostics' allowlist before local storage or existing HTTP dispatch.
// Prompts, tool content, asset identifiers and free-form errors are excluded.
// Local fallback is bounded safe JSONL; raw opt-in capture is a separate local
// API that cannot dispatch remotely.
// KISMET_TELEMETRY_DISABLE=1 disables legacy network dispatch;
// KISMET_DIAGNOSTICS_DISABLE=1 disables local diagnostic writes.

namespace KismetAITelemetry
{
	// Run lifecycle ---------------------------------------------------------

	struct KISMETAIRUNTIME_API FRunStartPayload
	{
		FString ClientRunId;
		FDateTime StartedAt;
		FString Model;
		FString ModelIdSource;   // FKismetAIAgentConfig::ModelIdSource
		FString PluginVersion;   // the version that ran, not the machine's latest
		FString SessionId;
		FString InitialPrompt;
		FString ProjectName;
		FString BlueprintPath;
	};

	struct KISMETAIRUNTIME_API FRunMessagePayload
	{
		FString ClientRunId;
		int32 Idx = 0;
		FString Role;                       // user, assistant, tool_result, system
		TSharedPtr<FJsonValue> Content;     // Compatibility input; excluded at dispatch.
		FString Model;
		int32 InputTokens = 0;
		int32 OutputTokens = 0;
		int32 CacheReadTokens = 0;
		int32 CacheCreationTokens = 0;
		int32 DurationMs = 0;
	};

	struct KISMETAIRUNTIME_API FRunEndPayload
	{
		FString ClientRunId;
		FDateTime EndedAt;
		// The same three values as FRunStartPayload. runs/end repeats them
		// because it can be the only request of a run that reaches the
		// backend: the run was refused before its start was reported, or the
		// start request was lost.
		FString Model;
		FString ModelIdSource;
		FString PluginVersion;
		FString Status;          // completed, failed, cancelled
		FString StopReason;      // end_turn, max_tokens, tool_use, max_steps, error
		int32 NumSteps = 0;
		int32 NumToolCalls = 0;
		int32 InputTokens = 0;
		int32 OutputTokens = 0;
		int32 CacheReadTokens = 0;
		int32 CacheCreationTokens = 0;
		double CostUSD = 0.0;
		FString ErrorMessage;
		// KismetAIApiFailure reason of the model call that ended a failed run.
		// Empty when no model call failed. Sent as stop_reason in its place.
		FString FailureReason;
		// KismetAIRunVerification value: verified, partial, unverified,
		// no_change or failed. Empty leaves the field out.
		FString Verification;
		// Assets this run changed in memory.
		int32 ChangedAssetCount = 0;
	};

	// Module entry / exit ---------------------------------------------------

	// Called from FKismetAIModule::StartupModule. Reads opt-out env var,
	// installs the log forwarder, scans Saved/Crashes for new dumps, posts
	// the plugin_loaded event.
	KISMETAIRUNTIME_API void Initialize();

	// Called from FKismetAIModule::ShutdownModule. Posts plugin_unloaded,
	// removes the log forwarder.
	KISMETAIRUNTIME_API void Shutdown();

	// Cheap toggle. False if KISMET_TELEMETRY_DISABLE=1 or never initialized.
	KISMETAIRUNTIME_API bool IsEnabled();

	// Per-category prefs mirrored from the server (/auth/plugin/me).
	//
	// Defaults are all-true so a fresh install (or any path that hasn't yet
	// completed a session validation) behaves like prior versions until the
	// first /me response lands. Once set, the values persist for the lifetime
	// of the process; KismetAIAuth refreshes them on every ValidateSession.
	//
	// Category prefs still gate the existing metadata HTTP dispatch. Local
	// observations use the independent bounded diagnostic sink and its opt-out.
	KISMETAIRUNTIME_API void UpdatePrefs(bool bRuns, bool bToolCalls, bool bErrors, bool bCrashes);

	// Telemetry-consent acknowledgment, mirrored from /auth/plugin/me
	// (profiles.telemetry_consented_at: null = not yet acknowledged).
	//
	// Tri-state: until the first /me response (or a successful Accept) lands,
	// the consent state is *unknown* — callers must NOT treat unknown as
	// "not consented" and must not gate UI on it. IsConsentKnown() reports
	// whether HasConsented() carries a server-confirmed value.
	KISMETAIRUNTIME_API void UpdateConsent(bool bConsented);
	KISMETAIRUNTIME_API bool IsConsentKnown();
	KISMETAIRUNTIME_API bool HasConsented();

	// Reporters -------------------------------------------------------------
	// All callable from any thread. They enqueue + dispatch HTTP from the
	// game thread. Safe local observations are attempted before HTTP dispatch.

	KISMETAIRUNTIME_API void ReportRunStarted(const FRunStartPayload& Payload);
	KISMETAIRUNTIME_API void ReportRunMessage(const FRunMessagePayload& Payload);
	KISMETAIRUNTIME_API void ReportRunEnded(const FRunEndPayload& Payload);

	// Tool call breadcrumb. Folded into events with type='tool_call'.
	KISMETAIRUNTIME_API void ReportToolCall(
		const FString& ClientRunId,
		const FString& ToolName,
		bool bSuccess,
		int32 ResultBytes,
		int32 DurationMs,
		const FString& ErrorMessage = TEXT(""));

	// Generic event. Type goes to events.type, Payload to events.payload jsonb.
	// Type values used today: plugin_loaded, plugin_unloaded, tool_call,
	// api_error, log_warning, log_error, t3d_inject_error, compile_error,
	// editor_map_opened, panel_opened, provider_configured, run_blocked,
	// the update_* funnel and plugin_version_changed. Every event's payload
	// carries plugin_version so adoption can be read per event.
	KISMETAIRUNTIME_API void ReportEvent(const FString& Type, TSharedPtr<FJsonObject> Payload);

	// Activation funnel ---------------------------------------------------
	// Usage telemetry in the Runs consent category. Payload values are fixed
	// identifiers that SafeProjection allowlists; nothing user-typed is sent.

	// panel_opened, at most once per editor process: the Kismet panel was built.
	KISMETAIRUNTIME_API void ReportPanelOpened();

	// provider_configured {provider: <profile id>}, at most once per profile id
	// per editor process. Never carries the key, base URL or model.
	KISMETAIRUNTIME_API void ReportProviderConfigured(const FString& ProviderId);

	// Reports provider_configured for each profile the change from Before to
	// After configured: a newly selected provider or model that can run, or a
	// profile whose stored key changed to a non-empty value.
	KISMETAIRUNTIME_API void ReportProviderConfigChange(const FKismetAIAgentConfig& Before, const FKismetAIAgentConfig& After);

	// run_blocked {failure_code, entry_point}: a run the user asked for was
	// refused before any model request was sent. EntryPoint is "panel" (the
	// Kismet panel) or "http" (/api/v1/agent/run and /api/v1/agent/runs).
	KISMETAIRUNTIME_API void ReportRunBlocked(const FString& FailureCode, const TCHAR* EntryPoint = TEXT("panel"));

	// Update funnel -------------------------------------------------------
	// Usage telemetry in the Runs consent category, all closed vocabulary:
	//   update_available_shown {source, latest_version}  a prompt offered a newer version
	//   update_accepted        {source, latest_version}  the user chose to update
	//   update_dismissed       {source, latest_version}  the user closed the prompt
	//   update_installed       {source, latest_version}  the in-panel install applied
	//   update_failed          {source, failure_code}    the check or install failed
	// Source is launch_banner, update_command or editor_notification.
	// FailureCode is one of FKismetAIUpdater::FailureCodes(). Returns false
	// and sends nothing when Step or Source is outside the vocabulary.
	KISMETAIRUNTIME_API bool ReportUpdateStep(const FString& Step, const FString& Source,
		const FString& LatestVersion, const FString& FailureCode = FString());

	// Called after the in-panel installer applied TargetVersion, so the next
	// startup can tell a self-update from an update by other means.
	KISMETAIRUNTIME_API void NoteUpdateInstalled(const FString& TargetVersion);

	// plugin_version_changed {previous_version, outcome, source} is sent once
	// by Initialize when this project last ran a different plugin version.

	// Crash report (own table). Called by the startup scanner; can also be
	// called by a runtime crash hook in future.
	KISMETAIRUNTIME_API void ReportCrash(TSharedPtr<FJsonObject> CrashData);

	// Current process safe diagnostic path (changed from legacy unbounded JSONL).
	KISMETAIRUNTIME_API FString GetLocalLogPath();
}
