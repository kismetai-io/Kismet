# Builds the installer: target\release\bundle\nsis\Kismet_<version>_x64-setup.exe
# Needs Rust, Node, the Visual Studio C++ tools, and the agent host built in Shipping (see the README).
$ErrorActionPreference = 'Stop'
$app = Split-Path $PSScriptRoot
$stage = Join-Path $app 'target\installer-files'
$hostDir = Join-Path $app 'agent-host\Binaries\Win64'

function Invoke-Checked([scriptblock]$command) {
    & $command
    if ($LASTEXITCODE -ne 0) { throw "failed with exit code ${LASTEXITCODE}: $command" }
}

Push-Location $app
$flags = $env:RUSTFLAGS
try {
    # Without this the programs carry the path of this user's folder in their messages.
    $env:RUSTFLAGS = "--remap-path-prefix=$env:USERPROFILE=~ --remap-path-prefix=$app=kismet"
    Invoke-Checked { cargo build --release --locked }
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory $stage | Out-Null
    Copy-Item target\release\kismet.exe $stage
    Copy-Item (Join-Path $hostDir 'KismetAgentHost-Win64-Shipping.exe') (Join-Path $stage 'KismetAgentHost.exe')
    Copy-Item (Join-Path $hostDir 'tbb12.dll'), (Join-Path $hostDir 'tbbmalloc.dll'), (Join-Path (Split-Path $app) 'LICENSE') $stage
    # The host and kismet.exe need the Visual C++ runtime, which a PC does not have to have.
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $vs = & $vswhere -latest -products * -property installationPath
    $crt = Get-ChildItem "$vs\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT" -Directory | Sort-Object FullName | Select-Object -Last 1
    if (-not $crt) { throw 'the Visual C++ runtime files were not found' }
    foreach ($dll in 'msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll') { Copy-Item (Join-Path $crt.FullName $dll) $stage }

    Push-Location desktop
    try { Invoke-Checked { npx --yes '@tauri-apps/cli@2.13.1' build --config tauri.installer.json } } finally { Pop-Location }
    Get-ChildItem target\release\bundle\nsis\*.exe | Select-Object Name, Length
}
finally { $env:RUSTFLAGS = $flags; Pop-Location }
