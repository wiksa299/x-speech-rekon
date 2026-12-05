param([switch]$RequireVulkan, [switch]$FullCatalog)

$ErrorActionPreference = 'Stop'
$stage = Resolve-Path dist/stage
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$dumpbin = Get-ChildItem "$vs/VC/Tools/MSVC/*/bin/Hostx64/x64/dumpbin.exe" |
    Sort-Object FullName -Descending | Select-Object -First 1
if (!$dumpbin) { throw 'Visual Studio dumpbin is unavailable' }

$engineFolder = Join-Path $stage 'X-Speech-Listen/bin'
if ($RequireVulkan -and !(Get-ChildItem $engineFolder -Filter '*ggml-vulkan.dll')) {
    throw 'Expected the Vulkan backend module'
}
$cpuBackends = Get-ChildItem $engineFolder -Filter '*ggml-cpu-*.dll'
if (-not ($cpuBackends.Name -match 'x64\.dll$') -or -not ($cpuBackends.Name -match 'haswell\.dll$')) {
    throw 'Expected both baseline and AVX2 CPU backends'
}
$files = @(
    'X-Speech-Listen/64/win.xpl',
    'X-Speech-Listen-Diagnostic/64/win.xpl',
    'X-Speech-Listen/bin/xsl-engine.exe',
    'tools/xsl-check.exe'
) + @(Get-ChildItem $engineFolder -Filter '*.dll' | ForEach-Object { "X-Speech-Listen/bin/$($_.Name)" })
foreach ($file in $files) {
    $binary = Join-Path $stage $file
    $info = & $dumpbin.FullName /headers /dependents $binary
    if ($LASTEXITCODE -or -not ($info -match '8664 machine')) { throw "Expected x86-64 PE at $file" }
    if ($info -match '(?i)\b(?:vcruntime|msvcp|libgcc|libstdc\+\+|libcurl|libcrypto)[\w+.-]*\.dll\b') {
        throw "Unexpected redistributable DLL dependency at $file"
    }
    if ($file -notmatch 'ggml-vulkan\.dll$' -and $info -match '(?i)\bvulkan-1\.dll\b') {
        throw "Vulkan must remain an optional dependency at $file"
    }
    if ($file.EndsWith('.xpl')) {
        $exports = & $dumpbin.FullName /exports $binary
        if ($LASTEXITCODE) { throw "Cannot read exports for $file" }
        foreach ($name in 'XPluginStart','XPluginStop','XPluginEnable','XPluginDisable','XPluginReceiveMessage') {
            if (-not ($exports -match "\b${name}\b")) { throw "Missing $name in $file" }
        }
    }
}

$zip = Join-Path (Resolve-Path dist) 'X-Speech-Listen-Windows-x86-64.zip'
Compress-Archive -Path "$stage/*" -DestinationPath $zip -Force
$check = Join-Path $env:RUNNER_TEMP ('Essai vocal été ' + $env:GITHUB_RUN_ID)
Expand-Archive -LiteralPath $zip -DestinationPath $check -Force
$plugin = Join-Path $check 'X-Speech-Listen'
cmake "-DPLUGIN_DIR=$plugin" -P "$PSScriptRoot/check-locales.cmake"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
$models = Join-Path $env:RUNNER_TEMP 'xsl-models'
$engine = Join-Path $plugin 'bin/xsl-engine.exe'
$verifier = Join-Path $check 'tools/xsl-check.exe'
$catalog = Join-Path $plugin 'catalog.json'
$entries = @(Get-Content -LiteralPath $catalog -Raw | ConvertFrom-Json | ForEach-Object { $_ })
$defaultByModel = @{}
foreach ($family in ($entries | Group-Object -Property id)) {
    $preferred = $family.Group | Where-Object { $_.PSObject.Properties['preferred'] -and $_.preferred } | Select-Object -First 1
    if (!$preferred) { $preferred = $family.Group | Where-Object quant -eq 'Q6_K' | Select-Object -First 1 }
    if (!$preferred) { $preferred = $family.Group | Where-Object quant -eq 'Q8_0' | Select-Object -First 1 }
    if (!$preferred) { $preferred = $family.Group | Select-Object -First 1 }
    $defaultByModel[$family.Name] = "$($preferred.id)/$($preferred.quant)"
}
if ($FullCatalog) {
    $profiles = @($entries | ForEach-Object { "$($_.id)/$($_.quant)" })
} else {
    $profiles = @($entries | ForEach-Object { $defaultByModel[$_.id] } | Select-Object -Unique)
}

Write-Host 'Checking the packaged engine protocol'
& $verifier --engine $engine --probe
if ($LASTEXITCODE) { exit $LASTEXITCODE }
foreach ($profile in $profiles) {
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        Write-Host "Fetching $profile (attempt $attempt of 3)"
        & $verifier --engine $engine --catalog $catalog --models $models --profile $profile --fetch
        if ($LASTEXITCODE -eq 0) { break }
        if ($attempt -eq 3) { throw "Could not fetch and verify $profile after $attempt attempts" }
        Start-Sleep -Seconds (5 * $attempt)
    }
}

$englishWav = Join-Path $plugin 'test-en.wav'
$fallbackProfile = $defaultByModel['parakeet-tdt_ctc-110m']
Write-Host 'Checking model discovery and CPU fallback'
& $verifier --engine $engine --catalog $catalog --models $models --wav $englishWav --expect-reference --verify-files --profile $fallbackProfile --compute vulkan/ci-unavailable --beam 3
if ($LASTEXITCODE) { exit $LASTEXITCODE }
foreach ($profile in $profiles) {
    if ($profile -eq $fallbackProfile) { continue } # Already exercised above.
    Write-Host "Testing file transcription and PTT for $profile"
    $options = @()
    if ($profile -like 'fluid-speech-*' -or $profile -like 'parakeet-tdt_ctc-110m/*') {
        $options = @('--beam', '3')
    } elseif ($profile -like 'gigaam-v4-e2e-rnnt/*') {
        $options = @('--beam', '3', '--expect-ranked')
    }
    & $verifier --engine $engine --catalog $catalog --models $models --wav $englishWav --expect-reference --profile $profile @options
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}
$parakeet = $defaultByModel['parakeet-tdt-0.6b-v3']
$nemotron = $defaultByModel['nemotron-3.5-asr-streaming-0.6b']
$gigaam = $defaultByModel['gigaam-multilingual-v2-e2e-rnnt']
foreach ($locale in 'fr','es') {
    Write-Host "Testing Parakeet, GigaAM and Nemotron with the $locale recording"
    $wav = Join-Path $plugin "test-$locale.wav"
    & $verifier --engine $engine --catalog $catalog --models $models --wav $wav --expect-reference --reference-language $locale --profile $parakeet
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
    & $verifier --engine $engine --catalog $catalog --models $models --wav $wav --expect-reference --reference-language $locale --profile $gigaam --language $locale
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
    $recognitionLocale = @{ fr = 'fr-FR'; es = 'es-ES' }[$locale]
    & $verifier --engine $engine --catalog $catalog --models $models --wav $wav --expect-reference --reference-language $locale --profile $nemotron --language $recognitionLocale
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}

$hash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
Set-Content -LiteralPath "$zip.sha256" -Value "$hash  $([IO.Path]::GetFileName($zip))" -Encoding ascii
