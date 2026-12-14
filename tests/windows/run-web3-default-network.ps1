# Actual default-OFF Java/NDK selected-network regression on the production VM.
# The shared track supplies unchanged binding expectations and400/60+60s bounds.
param([Parameter(Mandatory)][string] $Dir)
$ErrorActionPreference = 'Stop'
if (-not [string]::IsNullOrEmpty($env:GESHER_COHOST_NATIVE_NETWORK)) {
  throw 'Default network regression requires an absent operator native-network setting'
}
$failed = 0
$Dir = (Resolve-Path -LiteralPath $Dir).Path
$RuntimeExe = (Resolve-Path -LiteralPath (Join-Path $Dir 'dalvikvm.exe') -ErrorAction Stop).Path
$role = Get-Content -LiteralPath (Join-Path $Dir 'web3-production-role.json') -Raw | ConvertFrom-Json
$runtimeHash = (Get-FileHash -LiteralPath $RuntimeExe -Algorithm SHA256).Hash.ToLowerInvariant()
if ($role.role -ne 'production' -or $role.test_hook_compiled -ne $false -or
    $role.executable -cne 'dalvikvm.exe' -or $role.executable_sha256 -ne $runtimeHash) {
  throw 'Default network regression requires the accepted ordinary production VM, without a query-hook overlay'
}
Write-Host "ACTUAL_WEB3_DEFAULT_RUNTIME executable=$RuntimeExe sha256=$runtimeHash native-network-operator=absent"
function NoDrive([string] $p) { ($p -replace '\\', '/') -replace '^[A-Za-z]:', '' }
$root = Join-Path $env:RUNNER_TEMP "web3-default-network-$env:GITHUB_RUN_ID"
if (Test-Path -LiteralPath $root) { throw 'Refusing to reuse an existing default network root' }
foreach ($directory in 'system/framework/x86_64','system/fonts','system/etc','art','data','i18n/etc/icu','tzdata') {
  New-Item -ItemType Directory -Force (Join-Path $root $directory) | Out-Null
}
Copy-Item "$Dir/icudt*l.dat" (Join-Path $root 'i18n/etc/icu')
if (Test-Path "$Dir/tzdata") { Copy-Item -Recurse -Force "$Dir/tzdata/*" (Join-Path $root 'tzdata') }
Copy-Item "$Dir/framework/x86_64/*" (Join-Path $root 'system/framework/x86_64')
Copy-Item "$Dir/framework-res.apk" (Join-Path $root 'system/framework')
Copy-Item "$Dir/build.prop" (Join-Path $root 'system')
Copy-Item "$Dir/fonts/*.ttf" (Join-Path $root 'system/fonts')
Copy-Item "$Dir/fonts/fonts.xml" (Join-Path $root 'system/etc/fonts.xml')
Copy-Item "$Dir/fonts/windows-fonts.xml" (Join-Path $root 'system/etc/windows-fonts.xml')
$fontLink = Join-Path $root 'windows-fonts'
New-Item -ItemType Junction -Path $fontLink -Target (Join-Path $env:WINDIR 'Fonts') | Out-Null
$env:GESHER_WINDOWS_FONTS = NoDrive $fontLink
$env:ANDROID_ROOT = NoDrive "$root/system"
$env:ANDROID_ART_ROOT = NoDrive "$root/art"
$env:ANDROID_DATA = NoDrive "$root/data"
$env:ANDROID_I18N_ROOT = NoDrive "$root/i18n"
$env:ANDROID_TZDATA_ROOT = NoDrive "$root/tzdata"
$env:GESHER_REQUIRE_BOOT_IMAGE = '1'
. "$PSScriptRoot/tracks/54-web3.ps1" -Web3RuntimeExe $RuntimeExe -DefaultNetworkOnly
if ($null -eq $sd) { throw 'Default network device shutdown process was not recorded' }
$sd.Refresh()
if (-not $sd.HasExited -or $sd.ExitCode -ne 0) {
  Write-Host 'FAIL web3 default network: actual device shutdown did not finish0'
  $failed++
} else { Write-Host 'PASS web3 default network: actual fresh device shutdown exits0' }
if ($sd.HasExited) { $sd.Dispose() }
Write-Host "ACTUAL_WEB3_DEFAULT_NETWORK source=$env:GITHUB_SHA failures=$failed; production VM; native-network-operator=absent"
if ($failed) { exit 1 }
