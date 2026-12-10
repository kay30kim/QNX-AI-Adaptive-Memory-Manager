# Compatibility entrypoint. Target selection and QEMU lifecycle live in target.ps1.
param([Parameter(Position=0)][string]$Action='', [string]$Name='',
      [int]$MemoryMiB=2048, [int]$Cpus=2, [int]$Port=0,
      [string]$IdentityFile='', [string]$ImageRepo='', [switch]$RemoveDisk)
if ($MyInvocation.InvocationName -eq '.') {
    . (Join-Path $PSScriptRoot 'target.ps1') @PSBoundParameters
} else {
    & (Join-Path $PSScriptRoot 'target.ps1') @PSBoundParameters
}
