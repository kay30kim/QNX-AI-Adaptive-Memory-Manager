# Interactive local setup. Never prints or writes the key to a project file.
$ErrorActionPreference = 'Stop'
$secret = $null
$plain = $null
try {
    Write-Host 'Paste the complete OpenAI Secret at the hidden prompt, then press Enter.'
    Write-Host 'The existing saved key is replaced only after authentication succeeds.'
    $secret = Read-Host 'OpenAI Secret (hidden)' -AsSecureString
    $plain = [System.Net.NetworkCredential]::new('', $secret).Password
    if ([string]::IsNullOrWhiteSpace($plain)) {
        Write-Host 'Nothing was entered. No environment variables were changed.'
        exit 2
    }
    if (!$plain.StartsWith('sk-') -or $plain -match '\s' -or $plain -match '[^\x21-\x7e]') {
        Write-Host 'Invalid key format. Paste the Secret value only, without quotes or spaces. Nothing was changed.'
        exit 2
    }
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    # A model-list request checks authentication without generating tokens.
    $response = Invoke-WebRequest -Uri 'https://api.openai.com/v1/models' -Method Get `
        -Headers @{ Authorization = 'Bearer ' + $plain } -UseBasicParsing `
        -MaximumRedirection 0 -TimeoutSec 15 -ErrorAction Stop
    if ([int]$response.StatusCode -ne 200) {
        Write-Host 'Unexpected authentication response. Nothing was changed.'
        exit 2
    }
    [Environment]::SetEnvironmentVariable('OPENAI_API_KEY', $plain, 'User')
    $env:OPENAI_API_KEY = $plain
    Write-Host 'SUCCESS: authentication HTTP 200; key saved to the User environment.'
    Write-Host 'Open a new terminal before running the advisor. Do not share the key in chat.'
} catch {
    # Do not emit the exception, request headers, or response body.
    $status = $null
    if ($_.Exception.Response) { $status = [int]$_.Exception.Response.StatusCode }
    if ($status -eq 401) {
        Write-Host 'FAILED: OpenAI rejected this Secret (HTTP 401). Create a new API Secret and rerun. Existing saved values were not replaced.'
    } elseif ($status -eq 403) {
        Write-Host 'FAILED: project/key permissions denied this authentication check (HTTP 403). Check model-list permission. Existing saved values were not replaced.'
    } elseif ($status) {
        Write-Host "FAILED: authentication HTTP $status. Existing saved values were not replaced."
    } else {
        Write-Host 'FAILED: network, timeout, or local environment save error. No key details were logged.'
    }
    exit 2
} finally {
    $plain = $null
    if ($null -ne $secret) { $secret.Dispose() }
}
