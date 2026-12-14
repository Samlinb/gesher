# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Inventory only the dedicated synthetic transfer fixture, never ordinary data.
function Get-PortableTransferInventory {
    [CmdletBinding()]
    param([Parameter(Mandatory)][string] $DataDirectory,
          [switch] $AfterIsolationTransition,
          [AllowNull()][AllowEmptyCollection()][string[]] $ExpectedDirectories)

    if (-not $IsWindows -or $PSVersionTable.PSVersion -lt [version]'7.2') {
        throw 'The transfer inventory requires Windows PowerShell 7.2 or newer to inspect directory streams.'
    }
    $package = 'com.gesher.portablefixture'
    $requireDirectory = {
        param($Entry)
        if (-not $Entry.PSIsContainer -or
            ($Entry.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "Refusing transfer: userdata inventory contains a file or reparse point: $($Entry.FullName)"
        }
    }
    # Inspect each ancestor before descending. DE need not exist until the
    # first isolation transition creates its empty source generation.
    foreach ($relative in @('', 'data')) {
        $path = if ($relative) { Join-Path $DataDirectory $relative } else { $DataDirectory }
        & $requireDirectory (Get-Item -LiteralPath $path -Force -ErrorAction Stop)
    }
    $parents = @('data')
    $de = $null
    try { $de = Get-Item -LiteralPath (Join-Path $DataDirectory 'user_de') -Force -ErrorAction Stop }
    catch [System.Management.Automation.ItemNotFoundException] {
        if ($AfterIsolationTransition) { throw 'Refusing transfer: the transitioned DE parent is missing.' }
    }
    if ($null -ne $de) {
        & $requireDirectory $de
        $users = @(Get-ChildItem -LiteralPath $de.FullName -Force -ErrorAction Stop)
        foreach ($user in $users) { & $requireDirectory $user }
        if ($users.Count -gt 1 -or ($users.Count -eq 1 -and $users[0].Name -cne '0')) {
            throw 'Refusing transfer: unexpected DE users in the synthetic profile.'
        }
        if ($users.Count -eq 1) { $parents += 'user_de/0' }
        elseif ($AfterIsolationTransition) { throw 'Refusing transfer: the transitioned DE user is missing.' }
    }
    $retiredLeaf = $null
    $directories = [Collections.Generic.List[string]]::new()
    foreach ($parent in $parents) {
        $entries = @(Get-ChildItem -LiteralPath (Join-Path $DataDirectory $parent) -Force -ErrorAction Stop)
        foreach ($entry in $entries) { & $requireDirectory $entry }
        if (-not $AfterIsolationTransition -and $parent -ceq 'user_de/0' -and $entries.Count -eq 0) { continue }
        $live = @($entries | Where-Object { $_.Name -ceq $package })
        $count = if ($AfterIsolationTransition) { 2 } else { 1 }
        if ($live.Count -ne 1 -or $entries.Count -ne $count) {
            $names = @($entries | ForEach-Object { $_.Name }) -join ', '
            throw ('Refusing transfer: unexpected app userdata at {0}: {1}' -f $parent, $names)
        }
        if (-not $AfterIsolationTransition) { continue }
        $retired = @($entries | Where-Object { $_.Name -cne $package })[0]
        if ($retired.Name -cnotmatch '^com\.gesher\.portablefixture\.gesher-old-[0-9a-f]{32}-1$' -or
            ($null -ne $retiredLeaf -and $retired.Name -cne $retiredLeaf)) {
            throw 'Refusing transfer: retired fixture generations do not match the single isolation transition.'
        }
        $retiredLeaf = $retired.Name
        # Migration retains directory skeletons after scrubbing and deleting
        # every file. Walk explicitly so no reparse point is ever followed.
        $pending = [Collections.Generic.Stack[string]]::new()
        $pending.Push($parent + '/' + $retiredLeaf)
        while ($pending.Count) {
            $relative = $pending.Pop()
            $directory = Get-Item -LiteralPath (Join-Path $DataDirectory $relative) -Force -ErrorAction Stop
            & $requireDirectory $directory
            if (@(Get-Item -LiteralPath $directory.FullName -Stream '*' -ErrorAction Stop).Count -ne 0) {
                throw "Refusing transfer: a retired fixture directory has a data stream: $relative"
            }
            $directories.Add($relative)
            foreach ($entry in @(Get-ChildItem -LiteralPath $directory.FullName -Force -ErrorAction Stop)) {
                & $requireDirectory $entry
                $pending.Push($relative + '/' + $entry.Name)
            }
        }
    }
    [string[]] $observed = $directories.ToArray()
    [Array]::Sort($observed, [StringComparer]::Ordinal)
    if ($PSBoundParameters.ContainsKey('ExpectedDirectories')) {
        if (-not $AfterIsolationTransition -or $null -eq $ExpectedDirectories -or
            $observed.Count -ne $ExpectedDirectories.Count) {
            throw 'Refusing transfer: retired directory inventory differs from the authenticated source receipt.'
        }
        for ($index = 0; $index -lt $observed.Count; $index++) {
            if ($observed[$index] -cne $ExpectedDirectories[$index]) {
                throw 'Refusing transfer: retired directory inventory differs from the authenticated source receipt.'
            }
        }
    }
    return $observed
}
