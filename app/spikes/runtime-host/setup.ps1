# Links the plugin checkout into the two spike projects. The junctions are not committed.
param([string]$Plugin = "$PSScriptRoot\..\..\..\KismetAI")
$Plugin = (Resolve-Path $Plugin).Path
New-Item -ItemType Directory -Force "$PSScriptRoot\game\Plugins" | Out-Null
foreach ($l in @(@("$PSScriptRoot\game\Plugins\KismetAI", $Plugin), @("$PSScriptRoot\program\Source\KismetAIRuntime", "$Plugin\Source\KismetAIRuntime"), @("$PSScriptRoot\program\Config", "$Plugin\Config"), @("$PSScriptRoot\program\Scripts", "$Plugin\Scripts"))) {
	if (-not (Test-Path $l[0])) { New-Item -ItemType Junction -Path $l[0] -Target $l[1] | Out-Null }
}
# A Program target does not load the plugin, so it cannot find Config on disk: compile it in.
Set-Content -Encoding ascii "$PSScriptRoot\program\.embed-config" "1"
