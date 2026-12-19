#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"
#include "ScriptedTurn.h"

// Runs before the engine touches content. A Game target built this way has no
// cooked content, and engine init without it asserts while reading packages.
class FRuntimeHostModule final : public FDefaultGameModuleImpl
{
	virtual void StartupModule() override
	{
		FModuleManager::Get().LoadModuleChecked(TEXT("KismetAIRuntime"));
		const int32 Code = RunScriptedTurn();
		GLog->Flush();
		FPlatformMisc::RequestExitWithStatus(true, static_cast<uint8>(Code));
	}
};
IMPLEMENT_PRIMARY_GAME_MODULE(FRuntimeHostModule, RuntimeHost, "RuntimeHost");
