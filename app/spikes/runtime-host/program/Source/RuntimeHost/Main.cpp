#include "RequiredProgramMainCPPInclude.h"
#include "LiveTurn.h"

IMPLEMENT_APPLICATION(RuntimeHost, "RuntimeHost");

INT32_MAIN_INT32_ARGC_TCHAR_ARGV()
{
	GEngineLoop.PreInit(ArgC, ArgV);
	FString Live;
	const int32 Code = FParse::Value(FCommandLine::Get(), TEXT("live="), Live) ? RunLiveTurn(Live, FCommandLine::Get()) : RunScriptedTurn();
	RequestEngineExit(TEXT("Scripted turn finished"));
	FEngineLoop::AppPreExit();
	FEngineLoop::AppExit();
	return Code;
}
