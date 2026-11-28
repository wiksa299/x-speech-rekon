$ErrorActionPreference = 'Stop'
$stage = Resolve-Path dist/cuda
$cudaBin = Join-Path $stage 'X-Speech-Listen/bin'
foreach ($pattern in 'ggml-cuda.dll', 'cudart64_*.dll', 'cublas64_*.dll', 'cublasLt64_*.dll') {
    if (!(Get-ChildItem $cudaBin -Filter $pattern -File)) { throw "Missing $pattern" }
}

$dist = Resolve-Path dist
$name = 'X-Speech-Listen-CUDA-Windows-x86-64.zip'
$zip = Join-Path $dist $name
Compress-Archive -Path "$stage/*" -DestinationPath $zip -Force

$check = Join-Path $env:RUNNER_TEMP 'Listen CUDA package check'
Expand-Archive -LiteralPath (Join-Path $dist 'X-Speech-Listen-Windows-x86-64.zip') -DestinationPath $check -Force
Expand-Archive -LiteralPath $zip -DestinationPath $check -Force
$plugin = Join-Path $check 'X-Speech-Listen'
$verifier = Join-Path $check 'tools/xsl-check.exe'
$engine = Join-Path $plugin 'bin/xsl-engine.exe'
& $verifier --engine $engine --probe-microphone (Join-Path $plugin 'test-en.wav')
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& $verifier --engine $engine --catalog (Join-Path $plugin 'catalog.json') --models (Join-Path $env:RUNNER_TEMP 'xsl-models') `
    --profile 'parakeet-tdt-0.6b-v2/Q8_0' --wav (Join-Path $plugin 'test-en.wav') --compute 'cuda/ci-unavailable'
if ($LASTEXITCODE) { exit $LASTEXITCODE }

$digest = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
"$digest  $name" | Set-Content -LiteralPath "$zip.sha256" -Encoding ascii
