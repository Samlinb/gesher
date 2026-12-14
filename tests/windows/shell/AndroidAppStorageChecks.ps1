# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Runs the production storage worker against disposable app data. No WPF or VM.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../../tools/package/gesher-android-appdata.ps1')
$fixture = Join-Path ([IO.Path]::GetTempPath()) ('gesher-app-storage-' + [Guid]::NewGuid().ToString('N'))
function Await-StorageTask($task) {
    if (-not $task.Wait(10000)) { throw 'App storage worker did not complete in ten seconds' }
    return $task.GetAwaiter().GetResult()
}
try {
    $app = Get-GesherAppProfileDirectory $fixture 'com.example.storage'
    foreach ($folder in @('files','cache/nested','code_cache')) {
        [void][IO.Directory]::CreateDirectory((Join-Path $app $folder))
    }
    [IO.File]::WriteAllBytes((Join-Path $app 'files/keep'), [byte[]](1,2,3,4,5))
    [IO.File]::WriteAllBytes((Join-Path $app 'cache/nested/cached'), [byte[]](1,2,3))
    [IO.File]::WriteAllBytes((Join-Path $app 'code_cache/compiled'), [byte[]](1,2))
    $before = Await-StorageTask ([Gesher.AppStorage]::MeasureAsync($app))
    if ($before.TotalBytes -ne 10 -or $before.CacheBytes -ne 5 -or $before.Limited) {
        throw 'Storage totals must include data once and count both cache roots'
    }
    if (-not (Await-StorageTask ([Gesher.AppStorage]::ClearCacheAsync($app)))) { throw 'Cache cleanup failed' }
    $after = Await-StorageTask ([Gesher.AppStorage]::MeasureAsync($app))
    if ($after.TotalBytes -ne 5 -or $after.CacheBytes -ne 0 -or $after.Limited -or
        -not [IO.File]::Exists((Join-Path $app 'files/keep'))) {
        throw 'Cache cleanup changed persistent data or left cache contents'
    }
    $absent = Join-Path $fixture 'absent'
    $empty = Await-StorageTask ([Gesher.AppStorage]::MeasureAsync($absent))
    if ($empty.Limited -or $empty.TotalBytes -ne 0 -or
        -not (Await-StorageTask ([Gesher.AppStorage]::ClearCacheAsync($absent)))) {
        throw 'An app without a data directory should have empty storage'
    }
    $invalid = Join-Path $fixture 'not-a-directory'
    [IO.File]::WriteAllText($invalid, 'keep')
    $unreadable = Await-StorageTask ([Gesher.AppStorage]::MeasureAsync($invalid))
    if (-not $unreadable.Limited -or (Await-StorageTask ([Gesher.AppStorage]::ClearCacheAsync($invalid)))) {
        throw 'An invalid data directory must not report complete measurement or successful cleanup'
    }
    if ($env:OS -eq 'Windows_NT') {
        $locked = Join-Path $app 'cache/locked'
        [IO.File]::WriteAllText($locked, 'keep while locked')
        $stream = [IO.File]::Open($locked, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::None)
        try {
            if (Await-StorageTask ([Gesher.AppStorage]::ClearCacheAsync($app))) { throw 'A failed deletion reported success' }
        } finally { $stream.Dispose() }
        if (-not [IO.File]::Exists($locked)) { throw 'Locked cache file was removed' }
        if (-not (Await-StorageTask ([Gesher.AppStorage]::ClearCacheAsync($app)))) { throw 'Cache cleanup did not recover after unlocking' }
    }
    Write-Host 'PASS production app storage measurement, cleanup, error reporting and retry'
} finally {
    if (Test-Path -LiteralPath $fixture) { Remove-Item -LiteralPath $fixture -Recurse -Force }
}
