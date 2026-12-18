// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once
#include "CoreMinimal.h"
struct FKismetAIAgentConfig;
class FJsonObject;
namespace KismetAIRunSetup
{
	KISMETAIRUNTIME_API bool ReadOperatingContextLimit(const FJsonObject& Settings, int32& OutLimit, FString& OutError);
	// local_idle_timeout_seconds: absent means the default; anything but a whole
	// number in the supported range is refused, like the other run settings.
	KISMETAIRUNTIME_API bool ReadLocalIdleTimeout(const FJsonObject& Settings, int32& OutSeconds, FString& OutError);
	// The model a run would send. A profile with custom models takes any id
	// without spaces or a URL scheme; a fixed-catalog profile takes only its
	// own catalog or live-listed models. Never substitutes another model.
	KISMETAIRUNTIME_API bool ValidateModel(const FKismetAIAgentConfig& Config, FString& OutError);
	KISMETAIRUNTIME_API bool RequiresProviderConfirmation(const FJsonObject& Settings);
	// Checks provider migration and snapshots a verified skill before either launch path.
	// On refusal, OutFailureCode (when given) receives a stable snake_case reason:
	// invalid_settings, provider_unavailable, invalid_run_config, unknown_model,
	// provider_confirmation_required or skill_unavailable.
	KISMETAIRUNTIME_API bool Prepare(FKismetAIAgentConfig& Config, FString& Error, FString* OutFailureCode = nullptr);
}
