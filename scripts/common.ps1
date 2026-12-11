# Development-host helpers. Dot-sourcing only defines functions; it runs no tools.
function Resolve-ProjectPython {
    param([string]$Root, [string]$PythonExe)
    if (-not $PythonExe) { $PythonExe = $env:QNX_PYTHON }
    $saved = Join-Path $Root '.build/python-runtime.txt'
    if (-not $PythonExe -and (Test-Path -LiteralPath $saved)) {
        $candidate = (Get-Content -LiteralPath $saved -Raw).Trim()
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { $PythonExe = $candidate }
    }
    if (-not $PythonExe) {
        $candidate = Get-Command python.exe, python3.exe, python3, python -ErrorAction SilentlyContinue |
            Where-Object { $_.Source -and $_.Source -notlike '*Microsoft\WindowsApps*' } | Select-Object -First 1
        if ($candidate) { $PythonExe = $candidate.Source }
    }
    if (-not $PythonExe) { throw 'Python 3.10+ is required. Pass -PythonExe or set QNX_PYTHON; Windows Store aliases are not interpreters.' }
    $version = & $PythonExe -c 'import sys; print(310 if sys.version_info >= (3,10) else 0)'
    if ($LASTEXITCODE -ne 0 -or $version -notcontains '310') { throw 'A working Python 3.10+ interpreter is required.' }
    return $PythonExe
}

function Import-AdvisorKey {
    # No output: credentials must never enter a command line or build log.
    if (-not $env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY', 'User') }
    if (-not $env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY', 'Machine') }
}

function Build-Studio {
    param([string]$Root, [string]$Binary = '',
          [ValidateSet('microlp','highs')][string]$Engine = 'microlp', [switch]$Test)
    $cargo = Get-Command cargo.exe -ErrorAction SilentlyContinue
    if ($cargo) { $cargoExe = $cargo.Source }
    else {
        $localRust = Join-Path $Root '.build/rust'
        $cargoExe = Join-Path $localRust 'cargo/bin/cargo.exe'
        if (-not (Test-Path -LiteralPath $cargoExe)) { throw 'Rust/Cargo is required for the PC Studio tools.' }
        $env:CARGO_HOME = Join-Path $localRust 'cargo'
        $env:RUSTUP_HOME = Join-Path $localRust 'rustup'
    }
    if ($Engine -eq 'highs' -and -not $env:LIBCLANG_PATH -and (Test-Path 'C:\Program Files\LLVM\bin\libclang.dll')) {
        $env:LIBCLANG_PATH = 'C:\Program Files\LLVM\bin'
    }
    $verb = if ($Test) { 'test' } else { 'build' }
    $options = @($verb, '--release', '--locked', '--manifest-path', (Join-Path $Root 'host/memgov-studio/Cargo.toml'),
                 '--no-default-features', '--features', $Engine)
    if ($Binary) { $options += @('--bin', $Binary) }
    $savedKey = $env:OPENAI_API_KEY
    # Cargo discovers .cargo/config.toml from its working directory.
    Push-Location (Join-Path $Root 'host/memgov-studio')
    try {
        Remove-Item Env:OPENAI_API_KEY -ErrorAction SilentlyContinue
        & $cargoExe @options
        if ($LASTEXITCODE -ne 0) { throw "Studio $verb failed (exit $LASTEXITCODE)." }
    } finally { Pop-Location; $env:OPENAI_API_KEY = $savedKey }
}

function Build-AdvisorTools {
    param([string]$Root, [switch]$Qnx)
    $savedKey = $env:OPENAI_API_KEY
    try {
        Remove-Item Env:OPENAI_API_KEY -ErrorAction SilentlyContinue
        Build-Studio -Root $Root -Binary memgov-shadow
        if ($Qnx) {
            & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Root 'scripts/build-qnx.ps1')
            if ($LASTEXITCODE -ne 0) { throw 'QNX build failed.' }
        }
    } finally { $env:OPENAI_API_KEY = $savedKey }
}
