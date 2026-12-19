#include "RequiredProgramMainCPPInclude.h"
#include "ScriptedTurn.h"

IMPLEMENT_APPLICATION(RuntimeHost, "RuntimeHost");

INT32_MAIN_INT32_ARGC_TCHAR_ARGV()
{
	GEngineLoop.PreInit(ArgC, ArgV);
	const int32 Code = RunScriptedTurn();
	RequestEngineExit(TEXT("Scripted turn finished"));
	FEngineLoop::AppPreExit();
	FEngineLoop::AppExit();
	return Code;
}
