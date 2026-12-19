# Links the runtime into the host project. Run once per checkout. The links are not committed.
$Plugin = (Resolve-Path "$PSScriptRoot\..\..\KismetAI").Path
foreach ($l in @(@("$PSScriptRoot\Source\KismetAIRuntime", "$Plugin\Source\KismetAIRuntime"), @("$PSScriptRoot\Config", "$Plugin\Config"), @("$PSScriptRoot\Scripts", "$Plugin\Scripts"))) {
	if (-not (Test-Path $l[0])) { New-Item -ItemType Junction -Path $l[0] -Target $l[1] | Out-Null }
}
# A Program target does not load the plugin, so it cannot find Config on disk: compile it in.
Set-Content -Encoding ascii "$PSScriptRoot\.embed-config" "1"
