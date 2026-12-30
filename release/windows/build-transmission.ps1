#!/usr/bin/env pwsh

function global:Build-Transmission(
    [string] $PrefixDir,
    [string] $Arch,
    [string] $DepsPrefixDir,
    [string] $SourceDir,
    [string] $ArtifactsDir,
    [string] $UseQtVersion,
    [boolean] $PackDebugSyms
) {
    $BuildDir = Join-Path $SourceDir .build

    $env:PATH = @(
        (Join-Path $DepsPrefixDir bin)
        $env:PATH
    ) -join [System.IO.Path]::PathSeparator

    $ConfigOptions = @(
        '-DCMAKE_BUILD_TYPE=RelWithDebInfo'
        "-DCMAKE_INSTALL_PREFIX=${PrefixDir}"
        "-DCMAKE_PREFIX_PATH=${DepsPrefixDir}"
        '-DRUN_CLANG_TIDY=OFF'
    )

    Invoke-CMakeBuildAndInstall $SourceDir $BuildDir $ConfigOptions

    $InnoBuildDir = Join-Path $BuildDir dist inno
    if (Test-Path $InnoBuildDir) {
        Remove-Item -Path (Join-Path $InnoBuildDir '*-setup.exe') -Force -ErrorAction Ignore
    }
    Invoke-VcEnvCommand cmake --build $BuildDir --target pack-inno

    New-Item -Path $ArtifactsDir -ItemType Directory -ErrorAction Ignore | Out-Null
    $Installer = (Get-ChildItem (Join-Path $InnoBuildDir '*-setup.exe'))[0]
    Move-Item -Path $Installer.FullName -Destination $ArtifactsDir -Force

    if ($PackDebugSyms) {
        $DebugSymbolsDir = Join-Path $BuildDir dbg
        Remove-Item -Path $DebugSymbolsDir -Recurse -Force -ErrorAction Ignore
        New-Item -Path $DebugSymbolsDir -ItemType Directory | Out-Null

        foreach ($x in @('remote', 'create', 'edit', 'show', 'daemon', 'qt')) {
            Get-ChildItem -Path $BuildDir -Filter "retransmission-${x}.pdb" -Recurse | `
                Select-Object -First 1 | `
                ForEach-Object { Copy-Item -Path $_.FullName -Destination $DebugSymbolsDir }
        }

        $OpenSslLibSuffix = if ($Arch -eq 'x86') { '' } else { "-${Arch}" }
        foreach ($x in @('libcurl', "libcrypto-3${OpenSslLibSuffix}", "libssl-3${OpenSslLibSuffix}", 'z', 'dbus-1')) {
            Copy-Item -Path (Join-Path $DepsPrefixDir bin "${x}.pdb") -Destination $DebugSymbolsDir
        }

        $QtModules = @('Core', 'DBus', 'Gui', 'Network', 'Svg', 'Widgets')
        if ($UseQtVersion -eq '5') {
            $QtModules += @('WinExtras')
        }
        foreach ($x in $QtModules) {
            Copy-Item -Path (Join-Path $DepsPrefixDir bin "Qt${UseQtVersion}${x}.pdb") -Destination $DebugSymbolsDir
        }

        foreach ($x in @('gif', 'ico', 'jpeg', 'svg')) {
            Copy-Item -Path (Join-Path $DepsPrefixDir plugins imageformats "q${x}.pdb") -Destination $DebugSymbolsDir
        }

        if ($UseQtVersion -eq '6') {
            Copy-Item -Path (Join-Path $DepsPrefixDir plugins tls qopensslbackend.pdb) -Destination $DebugSymbolsDir
        }

        Copy-Item -Path (Join-Path $DepsPrefixDir plugins platforms qwindows.pdb) -Destination $DebugSymbolsDir

        $QtStyle = if ($UseQtVersion -eq '5') { 'windowsvista' } else { 'modernwindows' }
        Copy-Item -Path (Join-Path $DepsPrefixDir plugins styles "q${QtStyle}style.pdb") -Destination $DebugSymbolsDir

        $ArchiveStem = $Installer.BaseName -replace '-setup$', ''
        Invoke-NativeCommand cmake -E chdir $DebugSymbolsDir 7z a -y (Join-Path $ArtifactsDir "${ArchiveStem}-pdb.7z")
    }
}

function global:Test-Transmission([string] $DepsPrefixDir, [string] $SourceDir) {
    $BuildDir = Join-Path $SourceDir .build

    $env:PATH = @(
        (Join-Path $DepsPrefixDir bin)
        $env:PATH
    ) -join [System.IO.Path]::PathSeparator

    try {
        Invoke-VcEnvCommand cmake -E chdir $BuildDir ctest -T Test --output-on-failure
    } finally {
        Publish-CTestResults (Join-Path $BuildDir Testing '*' Test.xml)
    }
}
