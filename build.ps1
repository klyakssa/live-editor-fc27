# Сборка FC 27 Live Editor: dist\FC27LiveEditor.exe, dist\fc27_overlay.dll, dist\core_tests.exe.
# Нужны Visual Studio Build Tools (MSVC x64). Запуск: powershell -ExecutionPolicy Bypass -File build.ps1
# -Version 1.2.3 (или v1.2.3, как в теге) попадает в ресурс версии FC27LiveEditor.exe.
param([switch]$Debug, [string]$Version = '0.0.0')
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
Push-Location $root
try {
    if (-not (Test-Path 'third_party\imgui\imgui.cpp') -or -not (Test-Path 'third_party\minhook\src\hook.c')) {
        & git submodule update --init --recursive
        if ($LASTEXITCODE -ne 0) { throw 'Не удалось получить third_party (git submodule update).' }
    }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) { throw 'Не найден vswhere.exe. Установите Visual Studio Build Tools с MSVC x64.' }
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'Не найден MSVC x64 (Microsoft.VisualStudio.Component.VC.Tools.x86.x64).' }
    $vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'

    $match = [regex]::Match($Version, '^v?(\d+)\.(\d+)\.(\d+)')
    if (-not $match.Success) { throw "Версия должна быть вида 1.2.3 или v1.2.3, получено: $Version" }
    $ver = @($match.Groups[1].Value, $match.Groups[2].Value, $match.Groups[3].Value)
    New-Item -ItemType Directory -Force 'build\launcher' | Out-Null
    $versionHeader = "#define VER_MAJOR $($ver[0])`r`n#define VER_MINOR $($ver[1])`r`n#define VER_PATCH $($ver[2])`r`n#define VER_STRING `"$($ver -join '.').0`"`r`n"
    Set-Content -LiteralPath 'build\launcher\version.h' -Value $versionHeader -Encoding ASCII

    $opt = if ($Debug) { '/Od /Zi /MTd /D_DEBUG' } else { '/O2 /Zi /MT /DNDEBUG' }
    $common = "/nologo /c /utf-8 /std:c++20 /EHsc /permissive- /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX $opt"
    $ours = "$common /W4 /WX- /Ithird_party\imgui /Ithird_party\imgui\backends /Ithird_party\minhook\include"
    $third = "$common /W0 /Ithird_party\imgui /Ithird_party\imgui\backends /Ithird_party\minhook\include"
    $thirdC = "/nologo /c /W0 $opt /Ithird_party\minhook\include"
    $link = '/nologo /DEBUG /OPT:REF /OPT:ICF'

    # Списки исходников по группам. Объектные файлы для link выводятся из этих же списков
    # (cl /Fo<каталог>\ кладёт <имя>.obj), поэтому устаревшие .obj в каталогах сборки не попадают в link.
    $core = @('src\core\log.cpp', 'src\core\memory.cpp', 'src\core\scanner.cpp', 'src\core\backup.cpp',
              'src\core\private_new.cpp', 'src\core\skillpoints.cpp', 'src\core\gamedb.cpp',
              'src\core\playstyles.cpp', 'src\core\coachfavor.cpp',
              'src\core\matchrating.cpp', 'src\core\injury.cpp')
    $imgui = @('third_party\imgui\imgui.cpp', 'third_party\imgui\imgui_draw.cpp', 'third_party\imgui\imgui_tables.cpp',
               'third_party\imgui\imgui_widgets.cpp', 'third_party\imgui\backends\imgui_impl_win32.cpp',
               'third_party\imgui\backends\imgui_impl_dx12.cpp')
    $minhook = @('third_party\minhook\src\buffer.c', 'third_party\minhook\src\hook.c', 'third_party\minhook\src\trampoline.c',
                 'third_party\minhook\src\hde\hde64.c')
    $overlay = @(Get-ChildItem 'src\overlay\*.cpp' | Sort-Object Name | ForEach-Object { 'src\overlay\' + $_.Name })
    $launcher = @(Get-ChildItem 'src\launcher\*.cpp' | Sort-Object Name | ForEach-Object { 'src\launcher\' + $_.Name })
    $coreTests = @('tests\core_tests.cpp', 'src\overlay\settings.cpp')
    $dxHost = @('tests\dx12_host.cpp')

    # "a.cpp" "b.cpp"
    function Join-Sources([string[]]$files) { ($files | ForEach-Object { "`"$_`"" }) -join ' ' }
    # "build\x\a.obj" "build\x\b.obj"; одинаковые имена в одном каталоге перезаписали бы друг друга.
    function Join-Objects([string]$dir, [string[]]$files) {
        $names = @($files | ForEach-Object { [IO.Path]::GetFileNameWithoutExtension($_) })
        if (@($names | Sort-Object -Unique).Count -ne $names.Count) { throw "Одинаковые имена исходников в $dir." }
        ($names | ForEach-Object { "`"$dir\$_.obj`"" }) -join ' '
    }
    $thirdObj = (Join-Objects 'build\third' ($imgui + $minhook))
    $coreObj = Join-Objects 'build\core' $core
    $overlayObj = Join-Objects 'build\overlay' $overlay
    $launcherObj = Join-Objects 'build\launcher' $launcher

    foreach ($d in 'build\third', 'build\overlay', 'build\launcher', 'build\tests', 'build\core', 'dist') {
        New-Item -ItemType Directory -Force $d | Out-Null
    }
    # Устаревшие объектные файлы (например, от удалённого исходника) удаляются до компиляции.
    foreach ($d in 'build\third', 'build\overlay', 'build\launcher', 'build\tests', 'build\core') {
        Get-ChildItem -LiteralPath $d -Filter '*.obj' -File | Remove-Item -Force
    }

    $script = @"
@echo off
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "$vcvars" >nul || exit /b 1
cl $third /Fobuild\third\ /Fdbuild\third\ $(Join-Sources $imgui) || exit /b 2
cl $thirdC /Fobuild\third\ /Fdbuild\third\ $(Join-Sources $minhook) || exit /b 3
cl $ours /Fobuild\core\ /Fdbuild\core\ $(Join-Sources $core) || exit /b 4
cl $ours /Fobuild\overlay\ /Fdbuild\overlay\ $(Join-Sources $overlay) || exit /b 5
link $link /DLL /OUT:dist\fc27_overlay.dll /PDB:dist\fc27_overlay.pdb $overlayObj $coreObj $thirdObj d3d12.lib dxgi.lib user32.lib gdi32.lib shell32.lib ole32.lib bcrypt.lib imm32.lib dwmapi.lib || exit /b 6
cl $ours /Fobuild\launcher\ /Fdbuild\launcher\ $(Join-Sources $launcher) || exit /b 7
rc /nologo /i build\launcher /fo build\launcher\launcher.res src\launcher\launcher.rc || exit /b 8
link $link /SUBSYSTEM:WINDOWS /OUT:dist\FC27LiveEditor.exe /PDB:dist\FC27LiveEditor.pdb $launcherObj build\launcher\launcher.res "build\core\log.obj" user32.lib shell32.lib advapi32.lib || exit /b 9
cl $ours /Fobuild\tests\ /Fdbuild\tests\ $(Join-Sources $coreTests) || exit /b 10
link $link /SUBSYSTEM:CONSOLE /OUT:dist\core_tests.exe /PDB:dist\core_tests.pdb $(Join-Objects 'build\tests' $coreTests) $coreObj user32.lib shell32.lib ole32.lib bcrypt.lib || exit /b 11

cl $ours /Fobuild\tests\ /Fdbuild\tests\ $(Join-Sources $dxHost) || exit /b 12

link $link /SUBSYSTEM:CONSOLE /OUT:dist\dx12_host.exe /PDB:dist\dx12_host.pdb $(Join-Objects 'build\tests' $dxHost) d3d12.lib dxgi.lib user32.lib gdi32.lib || exit /b 13
"@
    $bat = Join-Path $root 'build\build.cmd'
    Set-Content -LiteralPath $bat -Value $script -Encoding ASCII
    # Через &, а не cmd /c "...": путь к репозиторию может содержать пробелы, & и скобки.
    & $bat
    if ($LASTEXITCODE -ne 0) { throw "Ошибка сборки (этап $LASTEXITCODE)." }
    # Настройки лаунчера: путь к игре у каждого свой, поэтому в git лежит только шаблон, а свой ini в dist\ не перезаписывается.
    if (-not (Test-Path 'dist\FC27LiveEditor.ini')) { Copy-Item 'config\FC27LiveEditor.ini' 'dist\FC27LiveEditor.ini' }
    Write-Host 'Готово: dist\FC27LiveEditor.exe, dist\fc27_overlay.dll, dist\core_tests.exe, dist\dx12_host.exe'
} finally { Pop-Location }
