$ErrorActionPreference = 'Stop'

# Point VITASDK at your softfp VitaSDK (see https://github.com/vitasdk-softfp/vdpm).
if (-not $env:VITASDK) {
    throw "VITASDK is not set. Point it at your softfp VitaSDK, e.g.  set VITASDK=C:\vitasdk"
}
$sdkRoot   = $env:VITASDK
$toolchain = Join-Path $sdkRoot 'share\vita.toolchain.cmake'
$gcc       = Join-Path $sdkRoot 'bin\arm-vita-eabi-gcc.exe'
$readelf   = Join-Path $sdkRoot 'bin\arm-vita-eabi-readelf.exe'
$nm        = Join-Path $sdkRoot 'bin\arm-vita-eabi-nm.exe'
$vitaGl    = if ($env:MCSM_VITAGL_ARCHIVE) {
    $env:MCSM_VITAGL_ARCHIVE
} else {
    Join-Path $sdkRoot 'arm-vita-eabi\lib\libvitaGL.a'
}
if (-not (Test-Path $toolchain) -or -not (Test-Path $gcc) -or
    -not (Test-Path $readelf) -or -not (Test-Path $nm) -or
    -not (Test-Path $vitaGl)) {
    throw "Softfp VitaSDK not found under $sdkRoot (need toolchain, compiler, readelf, nm, and libvitaGL.a)."
}

# Refuse the regular hard-float SDK. The loader and Android modules are softfp;
# suppressing this mismatch can produce a clean-looking but ABI-unsafe VPK.
$vitaGlAttrs = (& $readelf -A $vitaGl 2>&1 | Out-String)
if ($LASTEXITCODE -ne 0) {
    throw "Could not inspect vitaGL ABI at $vitaGl"
}
if ($vitaGlAttrs -match 'Tag_ABI_VFP_args:\s*VFP registers') {
    throw "Hard-float vitaGL detected at $vitaGl. Set VITASDK to the softfp SDK."
}
$vitaGlHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $vitaGl).Hash
Write-Host "[build] vitaGL SHA256=$vitaGlHash"
$knownGoodVitaGlHash = 'EA9110D0941EB961E09DA90F4BE034F0AAFEAAE83D8ACE03B69A889FE0F5C913'
if ($vitaGlHash -ne $knownGoodVitaGlHash) {
    throw "Wrong vitaGL archive at $vitaGl. Expected the device-tested no-splash archive $knownGoodVitaGlHash; got $vitaGlHash."
}
$env:PATH = "$sdkRoot\bin;$env:PATH"

$liveAreaDir = Join-Path $PSScriptRoot 'extras\livearea'
& (Join-Path $PSScriptRoot 'cmake\validate_livearea.ps1') -LiveAreaDir $liveAreaDir
if ($LASTEXITCODE -ne 0) { throw "LiveArea validation failed (exit $LASTEXITCODE)" }

$buildDir = Join-Path $PSScriptRoot 'build_local'

# Logging is opt-in: production/performance builds compile it out by default.
$logOpt = if ($env:ENABLE_TELEMETRY_LOGGING) { $env:ENABLE_TELEMETRY_LOGGING } else { 'OFF' }
Write-Host "[build] ENABLE_TELEMETRY_LOGGING=$logOpt"

cmake --fresh -S $PSScriptRoot -B $buildDir -G Ninja `
    "-DCMAKE_TOOLCHAIN_FILE=$(Join-Path $PSScriptRoot 'cmake\vita.toolchain.wrapper.cmake')" `
    "-DVITA_REAL_TOOLCHAIN_FILE=$toolchain" `
    "-DMCSM_VITAGL_ARCHIVE=$vitaGl" `
    -DCMAKE_BUILD_TYPE=Release -DSHADER_FORMAT=GLSL `
    "-DENABLE_TELEMETRY_LOGGING=$logOpt"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed (exit $LASTEXITCODE)" }
cmake --build $buildDir --parallel
if ($LASTEXITCODE -ne 0) { throw "CMake build failed (exit $LASTEXITCODE)" }

$builtElf = Join-Path $buildDir 'so_loader'
$elfSymbols = (& $nm $builtElf 2>&1 | Out-String)
if ($LASTEXITCODE -ne 0) { throw "Could not inspect built ELF symbols: $builtElf" }
if ($elfSymbols -match '(?m)\bsplashscreen_thread\s*$' -or
    $elfSymbols -match '(?m)\bvglGetCaveBuffer\s*$' -or
    $elfSymbols -match '(?m)\binvoke_splashscreen\s*$' -or
    $elfSymbols -match '(?m)\bis_splashscreen_active\s*$') {
    throw "vitaGL splash support entered the final ELF. Refusing to package the logo or its display-context handoff."
}
Write-Host '[build] vitaGL was compiled without splash support'

$releaseVpk = Join-Path $buildDir 'MCSM-2.0.vpk'
if (-not (Test-Path -LiteralPath $releaseVpk -PathType Leaf)) {
    throw "Expected release VPK was not created: $releaseVpk"
}
Write-Host "Built: $releaseVpk"
