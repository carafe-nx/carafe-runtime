$ErrorActionPreference = 'Stop'

if (Get-Command py -ErrorAction SilentlyContinue) {
    & py -3 (Join-Path $PSScriptRoot 'build-docker.py') @args
} else {
    & python (Join-Path $PSScriptRoot 'build-docker.py') @args
}
exit $LASTEXITCODE
