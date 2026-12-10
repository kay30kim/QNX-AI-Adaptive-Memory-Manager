param([switch]$NoBuild, [switch]$NoApi, [switch]$Observe, [switch]$NoBrowser,
      [switch]$Shell, [string]$SessionFile, [string]$PythonExe, [string]$Model,
      [ValidateRange(1024,65535)][int]$HttpPort=8765,
      [ValidateRange(1,86400)][int]$DurationSeconds)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (!$PythonExe) { $PythonExe = $env:QNX_PYTHON }
if (!$PythonExe -and (Test-Path (Join-Path $repo '.build/python-runtime.txt'))) {
    $PythonExe = (Get-Content (Join-Path $repo '.build/python-runtime.txt') -Raw).Trim()
}
if (!$PythonExe -or !(Test-Path -LiteralPath $PythonExe)) {
    $PythonExe = (Get-Command python.exe -ErrorAction Stop).Source
}
if (!$Shell -and !$NoBuild) {
    $localRust = Join-Path $repo '.build/rust'
    $cargo = Get-Command cargo.exe -ErrorAction SilentlyContinue
    if ($cargo) { $cargoExe = $cargo.Source }
    elseif (Test-Path (Join-Path $localRust 'cargo/bin/cargo.exe')) {
        $env:CARGO_HOME = Join-Path $localRust 'cargo'
        $env:RUSTUP_HOME = Join-Path $localRust 'rustup'
        $cargoExe = Join-Path $env:CARGO_HOME 'bin/cargo.exe'
    } else { throw 'Rust/Cargo is required to build Studio.' }
    $savedApiKey = $env:OPENAI_API_KEY
    try {
        Remove-Item Env:OPENAI_API_KEY -ErrorAction SilentlyContinue
        & $cargoExe build --release --locked --manifest-path (Join-Path $repo 'host/memgov-studio/Cargo.toml') --no-default-features --features microlp --bin memgov-studio
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally { $env:OPENAI_API_KEY = $savedApiKey }
}
if (!$Shell -and !$NoApi -and !$env:OPENAI_API_KEY) {
    $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY', 'User')
}
$options = @('--http-port', $HttpPort)
if ($SessionFile) { $options += @('--session', $SessionFile) }
if ($Model) { $options += @('--model', $Model) }
if ($NoApi) { $options += '--no-api' }
if ($Observe) { $options += '--observe' }
if ($NoBrowser) { $options += '--no-browser' }
if ($Shell) { $options += '--shell' }
if ($DurationSeconds) { $options += @('--duration', $DurationSeconds) }
& $PythonExe (Join-Path $PSScriptRoot 'manual_studio.py') @options
exit $LASTEXITCODE
