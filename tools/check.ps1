# Компиляция (без линковки) выбранных файлов теми же флагами, что build.ps1, в отдельный каталог.
# Пример: powershell -ExecutionPolicy Bypass -File tools\check.ps1 -Out build\check-core -Files src\core\memory.cpp,src\core\scanner.cpp
# -Files принимает массив или одну строку через запятую (так приходит при запуске через -File).
# -Link "<аргументы link.exe>" дополнительно линкует (пути относительно корня репозитория).
param([Parameter(Mandatory)][string[]]$Files, [Parameter(Mandatory)][string]$Out, [string]$Link = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) { throw 'Не найден vswhere.exe. Установите Visual Studio Build Tools с MSVC x64.' }
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'Не найден MSVC x64 (Microsoft.VisualStudio.Component.VC.Tools.x86.x64).' }
    $vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'

    $sources = @($Files | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
    if ($sources.Count -eq 0) { throw 'Не указаны файлы (-Files).' }
    New-Item -ItemType Directory -Force $Out | Out-Null
    $flags = '/nologo /c /utf-8 /std:c++20 /EHsc /permissive- /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /O2 /Zi /MT /DNDEBUG /W4 /Ithird_party\imgui /Ithird_party\imgui\backends /Ithird_party\minhook\include'
    # Кавычки вокруг каждого пути; "\\" перед закрывающей кавычкой, иначе cl прочитает \" как кавычку.
    $list = ($sources | ForEach-Object { "`"$_`"" }) -join ' '
    $outDir = $Out.TrimEnd('\')
    $bat = Join-Path (Resolve-Path -LiteralPath $Out).Path 'check.cmd'
    $body = "@echo off`r`nset `"PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%`"`r`ncall `"$vcvars`" >nul || exit /b 1`r`ncl $flags /Fd`"$outDir\\`" /Fo`"$outDir\\`" $list || exit /b 2`r`n"
    if ($Link) { $body += "link /nologo /DEBUG $Link || exit /b 3`r`n" }
    Set-Content -LiteralPath $bat -Value $body -Encoding ASCII
    & $bat
    exit $LASTEXITCODE
} finally { Pop-Location }
