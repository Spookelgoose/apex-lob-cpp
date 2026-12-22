$ErrorActionPreference = "Stop"
Set-Location "S:\Gemini\apex_lob"
if (-not (Test-Path "build\lob_engine.dll")) {
    .\build.ps1
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
$env:PYTHONPATH = "python"
python -m apex_lob serve --open
