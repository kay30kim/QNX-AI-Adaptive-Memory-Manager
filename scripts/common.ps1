# Development-host helpers. Dot-source; never calls an API or builds a target.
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
