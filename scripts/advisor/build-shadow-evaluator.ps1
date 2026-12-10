param([ValidateSet('microlp','highs')][string]$Engine = 'microlp', [switch]$Test)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$localRust = Join-Path $repo '.build\rust'
$cargo = Get-Command cargo.exe -ErrorAction SilentlyContinue
if ($cargo) { $cargoExe = $cargo.Source }
elseif (Test-Path (Join-Path $localRust 'cargo\bin\cargo.exe')) {
    $env:CARGO_HOME = Join-Path $localRust 'cargo'
    $env:RUSTUP_HOME = Join-Path $localRust 'rustup'
    $cargoExe = Join-Path $env:CARGO_HOME 'bin\cargo.exe'
} else { throw 'Rust/Cargo is required. Install Rust, then rerun this script. See docs/advisor/qnx-shadow-comparison.md.' }
$verb = if ($Test) { 'test' } else { 'build' }
& $cargoExe $verb --release --locked --manifest-path (Join-Path $repo 'host\memgov-studio\Cargo.toml') --no-default-features --features $Engine --bin memgov-shadow
exit $LASTEXITCODE
