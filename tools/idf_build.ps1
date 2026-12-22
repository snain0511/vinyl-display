# Build helper: sets up the ESP-IDF v5.5.5 environment and runs idf.py.
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File idf_build.ps1 [flash]
# Adjust the paths below if ESP-IDF is installed somewhere other than C:\Espressif,
# and the COM port if the board enumerates differently.
# MSYSTEM leaks in from Git Bash and makes idf_tools refuse to run ("MSys/Mingw
# is not supported"); drop it before anything else.
Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue
$env:IDF_TOOLS_PATH = 'C:\Espressif'
$env:IDF_PATH = 'C:\Espressif\frameworks\esp-idf-v5.5.5'
$env:PATH = 'C:\Espressif\python_env\idf5.5_py3.11_env\Scripts;C:\Espressif\tools\idf-git\2.44.0\cmd;' + $env:PATH
. 'C:\Espressif\frameworks\esp-idf-v5.5.5\export.ps1' | Out-Null
Set-Location (Join-Path $PSScriptRoot '..\firmware\vinyl-display')
if ($args.Count -gt 0 -and $args[0] -eq 'flash') {
    idf.py -p COM3 flash 2>&1 | Select-Object -Last 30
} else {
    idf.py build 2>&1 | Select-Object -Last 30
}