$ErrorActionPreference = 'Stop'
$planner = Join-Path $PSScriptRoot 'helpers/Get-TestTrackPlan.ps1'
$manifestPath = Join-Path $PSScriptRoot 'test-shards.json'
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
$tracks = @(Get-ChildItem "$PSScriptRoot/tracks" -Filter *.ps1 | Sort-Object Name)
$asts = @{}
$functions = @{}
foreach ($track in $tracks) {
  $tokens = $null; $errors = $null
  $ast = [Management.Automation.Language.Parser]::ParseFile($track.FullName, [ref]$tokens, [ref]$errors)
  if ($errors) { throw "Track parse errors: $($track.Name): $errors" }
  $asts[$track.Name] = $ast
  foreach ($definition in $ast.FindAll({ param($node)
    $node -is [Management.Automation.Language.FunctionDefinitionAst]
  }, $false)) { $functions[$definition.Name] = $track.Name }
}
# Every manifest shard must run in full CI and be accepted by the runner.
$shards = @($manifest.PSObject.Properties.Name)
# Read the real workflow and invoke its planner for every full-plan entry point.
$python = (Get-Command python3, python -ErrorAction SilentlyContinue | Select-Object -First 1).Source
if (-not $python) { throw 'Python is required for the CI shard contract' }
$repository = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
$contractJson = @'
import json
import os
from pathlib import Path
import sys
import yaml
root = Path(sys.argv[1])
sys.path.insert(0, str(root / 'tools/ci'))
import select_pr_jobs as planner
workflow = yaml.safe_load((root / '.github/workflows/ci.yml').read_text(encoding='utf-8'))
job = workflow['jobs']['test-shards']
plans = []
for event in ('push', 'workflow_dispatch', 'pull_request'):
    os.environ['GITHUB_EVENT_NAME'] = event
    os.environ['GITHUB_EVENT_PATH'] = str(root / 'absent-shard-contract-event.json')
    os.environ['GITHUB_SHA'] = '0' * 40
    _, reason, shards, _ = planner.plan_details(planner.load_workflow('ci'), 'ci')
    plans.append({'event': event, 'reason': reason, 'shards': shards})
print(json.dumps({
    'matrix': job['strategy']['matrix']['shard'],
    'os': job['strategy']['matrix']['os'],
    'output': workflow['jobs']['plan']['outputs']['shards'],
    'plans': plans,
}))
'@ | & $python - $repository
if ($LASTEXITCODE -ne 0) { throw 'Cannot inspect the actual CI shard plan' }
$matrixContract = $contractJson | ConvertFrom-Json
function Assert-TestShardMatrix($Contract, [string[]] $ExpectedShards) {
  $expression = '${{ fromJSON(needs.plan.outputs.shards != ''[]'' && needs.plan.outputs.shards || ''["native"]'') }}'
  if ($Contract.matrix -cne $expression) { throw 'test-shards matrix must consume the actual planner shard output' }
  if ($Contract.output -cne '${{ steps.selection.outputs.shards }}') { throw 'plan.shards output is not wired to the planner' }
  if (@($Contract.os).Count -ne 2 -or (Compare-Object $Contract.os @('windows-2022', 'windows-2025'))) {
    throw 'test-shards must cover both supported Windows runners'
  }
  if (@($Contract.plans).Count -ne 3 -or
      (Compare-Object @($Contract.plans.event) @('push', 'workflow_dispatch', 'pull_request'))) {
    throw 'Missing full-plan entry point'
  }
  foreach ($fullPlan in $Contract.plans) {
    if ($fullPlan.reason -cnotlike 'full CI*' -or
        @($fullPlan.shards).Count -ne $ExpectedShards.Count -or
        (Compare-Object $ExpectedShards @($fullPlan.shards))) {
      throw "Full plan omits or repeats manifest shards: $($fullPlan.event)"
    }
  }
}
function Assert-WindowingTrackOrder([string[]] $Names) {
  if (@($Names | Where-Object { $_ -eq '35-ime.ps1' }).Count -ne 1 -or
      $Names[-1] -cne '35-ime.ps1') {
    throw 'Windowing must run the session-changing IME track exactly once, last'
  }
  if (@($Names | Where-Object { $_ -eq '34-windows.ps1' }).Count -ne 1) {
    throw 'Windowing IME requires the earlier windows track'
  }
  $earlier = @($Names | Where-Object { $_ -ne '35-ime.ps1' })
  if (($earlier -join "`n") -cne (($earlier | Sort-Object) -join "`n")) {
    throw 'Windowing must preserve name order before the final IME track'
  }
}
function Assert-InputWebViewIsolation([string[]] $Desktop, [string[]] $Windowing) {
  # On Windows Server 2022, the same runtime and APK pass the WebView prefix
  # without track 33 and time out in authenticated large POST with track 33.
  # Preserve separate workers, including the actual runner's selected tracks.
  if (@($Desktop | Where-Object { $_ -eq '33-input.ps1' }).Count -ne 1 -or
      '37-webview.ps1' -in $Desktop -or '33-input.ps1' -in $Windowing -or
      @($Windowing | Where-Object { $_ -eq '37-webview.ps1' }).Count -ne 1) {
    throw 'Input must run in desktop and WebView in a separate windowing job'
  }
}
Assert-TestShardMatrix $matrixContract $shards
$runnerSet = (Get-Command (Join-Path $PSScriptRoot 'run-tests.ps1')).Parameters['Shard'].Attributes |
  Where-Object { $_ -is [Management.Automation.ValidateSetAttribute] }
if (Compare-Object $shards @($runnerSet.ValidValues | Where-Object { $_ -ne 'all' })) { throw 'run-tests.ps1 Shard values differ from test-shards.json' }
$covered = @()
$listedPlans = @{}
foreach ($shard in $shards) {
  $plan = & $planner -Shard $shard
  $listed = @(& (Join-Path $PSHOME 'pwsh') -NoProfile -File "$PSScriptRoot/run-tests.ps1" unused -Shard $shard -ListTracks)
  if ($LASTEXITCODE -ne 0 -or $listed.Count -ne $plan.Tracks.Count -or
      ($listed -join "`n") -cne ($plan.Tracks.Name -join "`n")) { throw "Runner selection or order differs for $shard" }
  $listedPlans[$shard] = $listed
  if ($shard -eq 'windowing') { Assert-WindowingTrackOrder $listed }
  $covered += $plan.Tracks.Name
  $availableFunctions = @{}
  foreach ($definition in $plan.Helpers) {
    $ast = [scriptblock]::Create($definition).Ast
    $name = $ast.EndBlock.Statements[0].Name
    $availableFunctions[$name] = $true
    if ($definition -match '\$PSScriptRoot') { throw "Imported helper depends on its source directory: $name" }
  }
  foreach ($track in $plan.Tracks) {
    $ast = $asts[$track.Name]
    foreach ($include in [regex]::Matches($ast.Extent.Text, '\.\s*\(Join-Path \$PSScriptRoot ''([^'']+\.ps1)''\)')) {
      foreach ($name in @($functions.Keys)) {
        if ($functions[$name] -eq $include.Groups[1].Value) { $availableFunctions[$name] = $true }
      }
    }
    foreach ($definition in $ast.FindAll({ param($node)
      $node -is [Management.Automation.Language.FunctionDefinitionAst]
    }, $false)) { $availableFunctions[$definition.Name] = $true }
    foreach ($command in $ast.FindAll({ param($node)
      $node -is [Management.Automation.Language.CommandAst]
    }, $true)) {
      $name = $command.GetCommandName()
      if ($name -and $functions.ContainsKey($name) -and -not $availableFunctions.ContainsKey($name)) {
        $parent = $command.Parent
        while ($parent -and $parent -isnot [Management.Automation.Language.FunctionDefinitionAst]) { $parent = $parent.Parent }
        if ($parent -and $functions[$name] -in $plan.Tracks.Name) { continue }
        throw "Missing function dependency in $shard/$($track.Name): $name from $($functions[$name])"
      }
    }
  }
  # These tracks consume runtime state, native types or evidence from earlier tracks.
  foreach ($pair in @(
      @('30-graphics.ps1', '32-fonts.ps1'), @('34-windows.ps1', '35-ime.ps1'),
      @('34-windows.ps1', '49-locale.ps1'),
      @('34-windows.ps1', '81-locale2.ps1'), @('49-locale.ps1', '81-locale2.ps1'),
      @('52-surfaces.ps1', '80-surface-invalidation.ps1'), @('52-surfaces.ps1', '84-ci-processes.ps1'),
      @('41-native-activity.ps1', '47-arm64.ps1'), @('44-native2.ps1', '46-native3.ps1'),
      @('44-native2.ps1', '66-native3-wide.ps1'), @('44-native2.ps1', '69-arm64-fpcr.ps1'),
      @('44-native2.ps1', '75-arm64-fpsr.ps1'), @('44-native2.ps1', '82-net4-resolver.ps1'),
      @('44-native2.ps1', '85-arm64-environment.ps1'), @('44-native2.ps1', '89-net-udp-trunc.ps1'),
      @('44-native2.ps1', '92-net-dns-wire.ps1'), @('38-media.ps1', '59-media3.ps1'),
      @('50-services.ps1', '57-devsvc.ps1'), @('50-services.ps1', '91-print.ps1'),
      @('51-windows3.ps1', '54-windows4.ps1'),
      @('60-boot-image.ps1', '61-aot2.ps1'), @('61-aot2.ps1', '62-aot3.ps1'),
      @('61-aot2.ps1', '73-aot3-shared-libraries.ps1'), @('94-framework-fixes.ps1', '95-compatibility-followup.ps1'),
      @('94-framework-fixes.ps1', '96-deep-compatibility.ps1'), @('94-framework-fixes.ps1', '97-lifecycle-contracts.ps1'),
      @('94-framework-fixes.ps1', '98-system-contracts.ps1'), @('94-framework-fixes.ps1', '99-android-windows-contracts.ps1'))) {
    $names = @($plan.Tracks.Name)
    if ($pair[1] -in $names -and ($pair[0] -notin $names -or $names.IndexOf($pair[0]) -ge $names.IndexOf($pair[1]))) {
      throw "Missing or reordered state dependency in ${shard}: $($pair -join ' -> ')"
    }
  }
  Write-Host "PASS  $shard covers $($plan.Tracks.Count) tracks with original helpers and ordered prerequisites"
}
if (@($covered | Sort-Object -Unique).Count -ne $tracks.Count) { throw 'Incomplete track coverage' }
Assert-InputWebViewIsolation -Desktop $listedPlans.desktop -Windowing $listedPlans.windowing

$tempBase = [IO.Path]::GetFullPath($(if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [IO.Path]::GetTempPath() }))
$temp = Join-Path $tempBase ('gesher-shards-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory $temp | Out-Null
function Reject([string] $Name, [scriptblock] $Action) {
  $rejected = $false
  try { & $Action | Out-Null } catch { $rejected = $true }
  if (-not $rejected) { throw "Accepted invalid plan: $Name" }
  Write-Host "PASS  rejects $Name"
}
try {
  $windowingNames = @((& $planner -Shard windowing).Tracks.Name)
  $desktopNames = @((& $planner -Shard desktop).Tracks.Name)
  Reject 'input moved into the WebView job' {
    Assert-InputWebViewIsolation -Desktop @($desktopNames | Where-Object { $_ -ne '33-input.ps1' }) `
      -Windowing ($windowingNames + @('33-input.ps1'))
  }
  Reject 'WebView moved into the input job' {
    Assert-InputWebViewIsolation -Desktop ($desktopNames + @('37-webview.ps1')) `
      -Windowing @($windowingNames | Where-Object { $_ -ne '37-webview.ps1' })
  }
  Reject 'missing isolated input coverage' {
    Assert-InputWebViewIsolation -Desktop @($desktopNames | Where-Object { $_ -ne '33-input.ps1' }) `
      -Windowing $windowingNames
  }
  Reject 'IME before later UI tracks' { Assert-WindowingTrackOrder @($windowingNames | Sort-Object) }
  Reject 'missing IME track' { Assert-WindowingTrackOrder @($windowingNames | Where-Object { $_ -ne '35-ime.ps1' }) }
  Reject 'duplicate IME track' { Assert-WindowingTrackOrder ($windowingNames + @('35-ime.ps1')) }
  Reject 'missing IME prerequisite' { Assert-WindowingTrackOrder @($windowingNames | Where-Object { $_ -ne '34-windows.ps1' }) }
  $reordered = @($windowingNames)
  $angleIndex = $reordered.IndexOf('31-angle.ps1')
  $popupIndex = $reordered.IndexOf('36-popups.ps1')
  $saved = $reordered[$angleIndex]
  $reordered[$angleIndex] = $reordered[$popupIndex]
  $reordered[$popupIndex] = $saved
  Reject 'reordered earlier UI tracks' { Assert-WindowingTrackOrder $reordered }
  $changed = $contractJson | ConvertFrom-Json
  $changed.matrix = '[native]'
  Reject 'matrix bypasses the planner' { Assert-TestShardMatrix $changed $shards }
  $changed = $contractJson | ConvertFrom-Json
  $changed.output = '${{ steps.selection.outputs.selected }}'
  Reject 'wrong planner output' { Assert-TestShardMatrix $changed $shards }
  $changed = $contractJson | ConvertFrom-Json
  $changed.os = @('windows-2022')
  Reject 'missing Windows runner' { Assert-TestShardMatrix $changed $shards }
  $changed = $contractJson | ConvertFrom-Json
  $changed.plans[0].shards = @($changed.plans[0].shards | Where-Object { $_ -ne 'native' })
  Reject 'full plan omits a shard' { Assert-TestShardMatrix $changed $shards }
  $changed = $contractJson | ConvertFrom-Json
  $changed.plans[1].shards += @($changed.plans[1].shards[0])
  Reject 'full plan repeats a shard' { Assert-TestShardMatrix $changed $shards }
  $changed = $contractJson | ConvertFrom-Json
  $changed.plans = @($changed.plans | Where-Object event -ne 'workflow_dispatch')
  Reject 'missing full-plan entry point' { Assert-TestShardMatrix $changed $shards }
  $fixtureManifest = Join-Path $temp 'shards.json'
  $fixtureTracks = Join-Path $temp 'tracks'
  New-Item -ItemType Directory $fixtureTracks | Out-Null
  foreach ($track in $tracks) { New-Item -ItemType File (Join-Path $fixtureTracks $track.Name) | Out-Null }
  Copy-Item $manifestPath $fixtureManifest
  New-Item -ItemType File (Join-Path $fixtureTracks '100-new.ps1') | Out-Null
  Reject 'unassigned new track' { & $planner -Shard native -TrackDirectory $fixtureTracks -ManifestPath $fixtureManifest }
  Remove-Item -LiteralPath (Join-Path $fixtureTracks '100-new.ps1')
  Remove-Item -LiteralPath (Join-Path $fixtureTracks $tracks[0].Name)
  Reject 'missing assigned track' { & $planner -Shard native -TrackDirectory $fixtureTracks -ManifestPath $fixtureManifest }
  $manifest.native.tracks += $manifest.desktop.tracks[0]
  $manifest | ConvertTo-Json -Depth 6 | Set-Content $fixtureManifest
  Reject 'duplicate owner' { & $planner -Shard native -ManifestPath $fixtureManifest }
  Reject 'unknown shard' { & $planner -Shard absent }
  Copy-Item $manifestPath $fixtureManifest -Force
  New-Item -ItemType File (Join-Path $fixtureTracks $tracks[0].Name) | Out-Null
  Reject 'missing helper definition' { & $planner -Shard native -TrackDirectory $fixtureTracks -ManifestPath $fixtureManifest }

  # Execute the production track loop and verdict with disposable tracks.
  $runner = [scriptblock]::Create((Get-Content "$PSScriptRoot/run-tests.ps1" -Raw)).Ast
  # Exercise the real runner normalization and Web3 classpath construction with
  # a relative runtime directory, then change CWD exactly as its setup child does.
  # These tiny files establish path resolution only; no Java/ART is executed.
  $normalize = @($runner.EndBlock.Statements | Where-Object {
    $_ -is [Management.Automation.Language.AssignmentStatementAst] -and $_.Left.Extent.Text -ceq '$Dir'
  })
  $noDrive = @($runner.FindAll({ param($node)
    $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -ceq 'NoDrive'
  }, $false))
  $bootClassPath = @($asts['54-web3.ps1'].FindAll({ param($node)
    $node -is [Management.Automation.Language.AssignmentStatementAst] -and $node.Left.Extent.Text -ceq '$bcpWeb3'
  }, $true))
  if ($normalize.Count -ne 1 -or $noDrive.Count -ne 1 -or $bootClassPath.Count -ne 1) { throw 'Missing production runtime path construction' }
  $runtimeFixture = Join-Path $temp 'runtime with spaces'
  New-Item -ItemType Directory $runtimeFixture | Out-Null
  foreach ($name in 'core-oj', 'core-libart', 'core-icu4j', 'framework', 'gesher-app') {
    Set-Content -LiteralPath (Join-Path $runtimeFixture "$name.jar") 'isolated path fixture, never loaded'
  }
  foreach ($inputPath in 'runtime with spaces', $runtimeFixture) {
    & {
      Push-Location $temp
      try {
        $Dir = $inputPath
        . ([scriptblock]::Create($normalize[0].Extent.Text))
        . ([scriptblock]::Create($noDrive[0].Extent.Text))
        . ([scriptblock]::Create($bootClassPath[0].Extent.Text))
        Set-Location -LiteralPath $Dir
        foreach ($jar in $bcpWeb3 -split ':') {
          if (-not (Test-Path -LiteralPath $jar -PathType Leaf)) { throw "Web3 child CWD cannot resolve original boot jar: $jar" }
        }
      } finally { Pop-Location }
    }
  }
  Write-Host 'PASS  production relative/absolute runtime paths retain all boot jars after child CWD changes'
  $loop = @($runner.EndBlock.Statements | Where-Object { $_ -is [Management.Automation.Language.ForEachStatementAst] -and $_.Condition.Extent.Text -eq '$testTracks' })
  if ($loop.Count -ne 1) { throw 'Production track loop not found' }
  $verdict = $runner.EndBlock.Statements[-1].Extent.Text
  $trackFile = Join-Path $temp 'fixture.ps1'
  $harness = Join-Path $temp 'run.ps1'
  @'
param([string] $TrackFile)
$ErrorActionPreference = 'Stop'
$failed = 0
$Shard = 'fixture'
$testTracks = @(Get-ChildItem -LiteralPath (Split-Path $TrackFile) -Filter '*-track.ps1' | Sort-Object Name)
'@ + "`n$($loop[0].Extent.Text)`n$verdict" | Set-Content $harness
  foreach ($case in @(
      @{ Name = 'success'; Body = 'Write-Host "PASS  fixture"'; Exit = 0 },
      @{ Name = 'assertion failure'; Body = '$script:failed++; Write-Host "FAIL  fixture"'; Exit = 1 },
      @{ Name = 'exception'; Body = 'throw "fixture error"'; Exit = 1 })) {
    $firstTrack = Join-Path $temp '01-track.ps1'
    $secondTrack = Join-Path $temp '02-track.ps1'
    # Existing tracks use $t for their own measurements/fixtures. Dot-sourcing
    # them must not erase the runner's timing or failure-report track identity.
    Set-Content $firstTrack ('function SharedFixture { "original helper" }; $fixtureState = 42; $t = @{}' + "`n" + $case.Body)
    Set-Content $secondTrack 'if ((SharedFixture) -ne "original helper" -or $fixtureState -ne 42) { throw "Lost track scope" }'
    $output = & (Join-Path $PSHOME 'pwsh') -NoProfile -File $harness $trackFile 2>&1
    if ($LASTEXITCODE -ne $case.Exit) { throw "Wrong verdict for $($case.Name): $LASTEXITCODE $output" }
    $text = $output -join "`n"
    if ($case.Name -eq 'exception') {
      if ($text -notmatch 'FAIL  test script 01-track\.ps1:') { throw "Lost failure track identity: $text" }
    } else {
      foreach ($name in '01-track.ps1', '02-track.ps1') {
        if ($text -notmatch ('TRACK_END shard=fixture track=' + [regex]::Escape($name) + ' elapsedMs=\d+')) {
          throw "Lost completed track identity: $text"
        }
      }
    }
    Write-Host "PASS  production loop propagates $($case.Name)"
  }
} finally {
  if ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($temp)) -ne $tempBase.TrimEnd([IO.Path]::DirectorySeparatorChar)) {
    throw 'Refusing cleanup outside the test temporary directory'
  }
  Remove-Item -LiteralPath $temp -Recurse -Force
}
exit 0
