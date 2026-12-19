// Copyright (c) 2026 Artem Tarasov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"

// Plugin version arithmetic shared by the updater and update telemetry.
namespace KismetAIVersion
{
	// Numeric three-part compare: -1 when A < B, 0 when equal, +1 when A > B.
	// A leading "v" is ignored, missing parts count as 0 and each part compares
	// as a number, so 0.10.10 > 0.10.9. A pre-release suffix ("-beta.1") is
	// ignored: 0.11.0-beta.1 compares equal to 0.11.0.
	KISMETAIRUNTIME_API int32 Compare(const FString& A, const FString& B);

	// The running plugin's VersionName from its descriptor; empty when the
	// plugin is not found.
	KISMETAIRUNTIME_API FString Current();

	// For a program that hosts the runtime without the plugin: what Current
	// returns from now on. Call it before any other thread starts.
	KISMETAIRUNTIME_API void SetForHost(const FString& Version);
}
