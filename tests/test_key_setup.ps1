# No real API request or credential change. Exercise refusal paths in child shells.
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$setup = (Join-Path $repo 'scripts/advisor/set-openai-key.ps1').Replace("'", "''")
$before = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY', 'User')
foreach ($case in @('empty', 'malformed', 'network')) {
    $input = switch ($case) {
        'empty' { 'New-Object System.Security.SecureString' }
        'malformed' { "ConvertTo-SecureString 'not-a-secret' -AsPlainText -Force" }
        'network' { "ConvertTo-SecureString 'sk-test-only-not-a-real-key' -AsPlainText -Force" }
    }
    $command = "function Read-Host { param(`$Prompt, [switch]`$AsSecureString) $input }; function Invoke-WebRequest { throw 'simulated network failure' }; & '$setup'; exit `$LASTEXITCODE"
    $output = @(& powershell -NoProfile -Command $command) -join "`n"
    $code = $LASTEXITCODE
    if ($code -ne 2) { throw "Expected setup rejection for $case" }
    if ($output -match 'sk-test-only|not-a-secret|simulated network failure') { throw 'Unexpected sensitive/raw error output' }
    $after = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY', 'User')
    if ($before -cne $after) { throw 'Failed setup changed the User environment' }
    Write-Output "PASS: $case rejected without changing the saved key or printing input."
}
