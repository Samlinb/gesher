# Use the same reviewed compiler on every Windows image. ISCC.exe is only a
# frontend; its file-version resource is not the compiler engine version.
$ErrorActionPreference = 'Stop'
$version = '6.7.4'
$digest = 'a549929319f9120716677c685535ca4671e4b937b5fdc87e2585f32d8eb30e8c'
$setup = Join-Path $env:RUNNER_TEMP "innosetup-$version.exe"
$directory = Join-Path $env:RUNNER_TEMP "gesher-inno-$version"

Invoke-WebRequest -Uri "https://github.com/jrsoftware/issrc/releases/download/is-6_7_4/innosetup-$version.exe" -OutFile $setup
if ((Get-FileHash -LiteralPath $setup -Algorithm SHA256).Hash.ToLowerInvariant() -cne $digest) {
    throw 'The pinned Inno Setup download does not match its reviewed SHA-256'
}
$process = Start-Process -FilePath $setup -ArgumentList @(
    '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-', "/DIR=`"$directory`""
) -Wait -PassThru
if ($process.ExitCode -ne 0) { throw "Inno Setup installation failed: $($process.ExitCode)" }

$compiler = Join-Path $directory 'ISCC.exe'
$hebrew = Join-Path $directory 'Languages\Hebrew.isl'
if (-not (Test-Path -LiteralPath $compiler -PathType Leaf) -or
    -not (Test-Path -LiteralPath $hebrew -PathType Leaf)) {
    throw 'The pinned Inno Setup installation is missing its compiler or Hebrew language file'
}
$env:GESHER_ISCC = $compiler
"GESHER_ISCC=$compiler" | Out-File -FilePath $env:GITHUB_ENV -Encoding utf8 -Append
Write-Host "Pinned Inno Setup ${version}: $compiler"
# The required production-script compiler tests check ISPP's actual engine
# version and supported syntax, then compile both complete packaging modes.
