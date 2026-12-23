# Builds dist\DeskpanelCompanion.exe: the Companion as one file with no console window, for a PC without Python.
#
#   powershell -ExecutionPolicy Bypass -File build.ps1
#
# Needs Python 3.12 or newer on the PC that builds. Nothing is installed into that Python: the build keeps its
# own environment in a local temp folder (PyInstaller on a network share is slow and trips over locked files).
# The new .exe is run once with --selftest before it is handed over: a build that left a module out stops here.
$ErrorActionPreference = "Stop"
$src = $PSScriptRoot
$work = Join-Path ([IO.Path]::GetTempPath()) "deskpanel-companion-build"
$py = Join-Path $work "venv\Scripts\python.exe"

if (-not (Test-Path $py)) {
    python -m venv (Join-Path $work "venv")
    if ($LASTEXITCODE) { throw "python -m venv failed: is Python 3.12 or newer installed?" }
}
& $py -m pip install --quiet --disable-pip-version-check -r (Join-Path $src "requirements.txt") pyinstaller
if ($LASTEXITCODE) { throw "pip install failed" }

$code = Join-Path $work "src"
Remove-Item $code -Recurse -Force -ErrorAction SilentlyContinue
New-Item $code -ItemType Directory | Out-Null
Copy-Item (Join-Path $src "*.py"), (Join-Path $src "companion.example.json") $code

Push-Location $code
try {
    # the tray's own picture as the file's icon
    & $py -c "import tray; tray._icon().save('companion.ico', sizes=[(16, 16), (32, 32), (48, 48), (64, 64)])"
    if ($LASTEXITCODE) { throw "drawing the icon failed" }
    # ponytail: one file means Windows unpacks it into %TEMP% at every start. On a PC that stays up for weeks, a
    # temp cleaner can remove a library the app has not loaded yet; an action then fails with ModuleNotFoundError
    # in the log, and restarting the app cures it. If that shows up: --runtime-tmpdir, or --onedir (a folder).
    # winrt's packages load one another by name at run time, which PyInstaller cannot see: take all of them.
    & $py -m PyInstaller --noconfirm --clean --log-level WARN --onefile --windowed --name DeskpanelCompanion `
        --icon companion.ico --add-data "companion.example.json:." --collect-submodules winrt companion.py
    if ($LASTEXITCODE) { throw "PyInstaller failed" }
} finally {
    Pop-Location
}

$exe = Join-Path $code "dist\DeskpanelCompanion.exe"
$report = Join-Path $work "selftest.txt"
Remove-Item $report -ErrorAction SilentlyContinue
$run = Start-Process $exe -ArgumentList "--selftest", "`"$report`"" -Wait -PassThru
$said = if (Test-Path $report) { Get-Content $report -Raw } else { "it wrote no report (exit code $($run.ExitCode))" }
if ($run.ExitCode -ne 0 -or $said -ne "ok") { throw "the new .exe failed its own check:`n$said" }

$out = Join-Path $src "dist"
New-Item $out -ItemType Directory -Force | Out-Null
Copy-Item $exe $out -Force
"built and checked: $(Join-Path $out 'DeskpanelCompanion.exe') ($([math]::Round((Get-Item $exe).Length / 1MB)) MB)"
