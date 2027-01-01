# Dot-source to activate this checkout's toolchain in the current PowerShell session.
param([switch]$Setup)

$projectRoot = Split-Path -Parent $PSScriptRoot
$env:IDF_PATH = Join-Path $projectRoot '.esp/idf'
$env:IDF_TOOLS_PATH = Join-Path $projectRoot '.esp/tools'
$env:CCACHE_DIR = Join-Path $projectRoot '.esp/ccache'
$env:IDF_COMPONENT_CACHE_PATH = Join-Path $projectRoot '.esp/components'
$env:PYTHONUTF8 = '1'
$idfRevision = '90072eb93770b5edeea9fe97456a240fc71645fd'

if ($Setup -and !(Test-Path $env:IDF_PATH)) {
    git -c core.longpaths=true clone --branch v5.5.7 --depth=1 --recursive --shallow-submodules --jobs 8 https://github.com/espressif/esp-idf.git $env:IDF_PATH
    if ($LASTEXITCODE) { throw 'ESP-IDF clone failed' }
}
if (!(Test-Path "$env:IDF_PATH/.git")) { throw 'Run . ./tools/idf.ps1 -Setup first' }
if ((git -C $env:IDF_PATH rev-parse HEAD) -ne $idfRevision) { throw 'Expected ESP-IDF v5.5.7' }
if ($Setup) {
    git -C $env:IDF_PATH -c core.longpaths=true submodule update --init --recursive --depth 1 --jobs 8
    if ($LASTEXITCODE) { throw 'Incomplete ESP-IDF submodules' }
    python "$env:IDF_PATH/tools/idf_tools.py" --non-interactive install --targets=esp32s3
    if ($LASTEXITCODE) { throw 'SDK tool installation failed' }
    python "$env:IDF_PATH/tools/idf_tools.py" --non-interactive install ninja
    if ($LASTEXITCODE) { throw 'Ninja installation failed' }
    python "$env:IDF_PATH/tools/idf_tools.py" --non-interactive install-python-env
    if ($LASTEXITCODE) { throw 'Python environment installation failed' }
}
. "$env:IDF_PATH/export.ps1"
if (!(Get-Command xtensa-esp-elf-g++ -ErrorAction SilentlyContinue)) { throw 'Xtensa compiler missing' }
