$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    & py -3 -m mpcna @args
    $taskExitCode = $LASTEXITCODE
} finally {
    Pop-Location
}
exit $taskExitCode
