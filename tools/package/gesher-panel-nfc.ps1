# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Settings > Device > NFC reader: the user's NFC reader markings (docs/devices.md, "NFC reader
# mode"; docs/decisions/0099-nfc-reader-mode-over-pcsc.md) and the offer to mark a reader that
# looks contactless. A reader counts as the PC's NFC reader only by the user's explicit choice:
# this file writes the nfc-readers file only after the user chose a button for that reader.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# The markings as the runtime reads them (nfc_session.cc ParseReaderMarkings, and the protected
# runtime's NfcReaderMarkings in protected_runtime_session.cc): at most 4096 bytes of UTF-8 as
# Measure-NfcReaderMarkings counts them, entries separated by new lines or '|', each trimmed of
# spaces, tabs and CRs, "+NAME" (the PC's NFC reader) or "-NAME" (not NFC, which wins), NAME the
# exact PC/SC reader name, and only the first 16 entries count. Usable is false where either reader may count no marking at all: an
# oversized file, invalid UTF-8, a control character other than a line end, or a byte order mark
# past the start. Mentioned holds every name the file marks, counted or not.
# The length the runtime's 4096-byte limit sees, the longest of its routes: the file's bytes
# (gesher-app and the protected runtime read at most 4096), plus 2 for each character past
# U+FFFF, which the Java route (WindowsNfc.markings, whose own limit counts UTF-16 units and
# so never less) hands to ParseReaderMarkings through JNI's modified UTF-8 (nfc_jni.cc) as 6
# bytes instead of 4. In valid UTF-8 each such character has one lead byte F0-F7.
function Measure-NfcReaderMarkings([byte[]] $Bytes) {
    if ($null -eq $Bytes) { return 0 }
    $length = $Bytes.Length
    foreach ($byte in $Bytes) { if (($byte -band 0xF8) -eq 0xF0) { $length += 2 } }
    return $length
}

function Read-NfcReaderMarkings([byte[]] $Bytes) {
    $result = @{
        Usable = $true; Text = ''; Bom = $false
        Nfc = [System.Collections.Generic.List[string]]::new()
        NotNfc = [System.Collections.Generic.List[string]]::new()
        Mentioned = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    }
    if ($null -eq $Bytes -or $Bytes.Length -eq 0) { return $result }
    if ($Bytes.Length -gt 4096) { $result.Usable = $false; return $result }
    try { $text = [Text.UTF8Encoding]::new($false, $true).GetString($Bytes) }
    catch { $result.Usable = $false; return $result }
    if ((Measure-NfcReaderMarkings $Bytes) -gt 4096) { $result.Usable = $false; return $result }
    if ($text.Length -gt 0 -and [int]$text[0] -eq 0xFEFF) { $result.Bom = $true; $text = $text.Substring(1) }
    for ($index = 0; $index -lt $text.Length; $index++) {
        $code = [int]$text[$index]
        if ($code -eq 10) { continue }
        # A CR counts only as part of a line end: elsewhere one reader drops it and the other does not.
        if ($code -eq 13 -and ($index + 1 -eq $text.Length -or [int]$text[$index + 1] -eq 10)) { continue }
        if ($code -lt 32 -or $code -eq 127 -or $code -eq 0xFEFF) { $result.Usable = $false; return $result }
    }
    $result.Text = $text
    $counted = 0
    foreach ($segment in $text.Split([char[]]@([char]10, [char]'|'))) {
        $entry = $segment.Trim([char[]]@([char]' ', [char]9, [char]13))
        if ($entry.Length -lt 2 -or ($entry[0] -cne [char]'+' -and $entry[0] -cne [char]'-')) { continue }
        $name = $entry.Substring(1)
        [void]$result.Mentioned.Add($name)
        if ($counted -ge 16) { continue }
        if ($entry[0] -ceq [char]'+') { $result.Nfc.Add($name) } else { $result.NotNfc.Add($name) }
        $counted++
    }
    return $result
}

# 'nfc', 'not-nfc', or $null (no marking counts for the reader: not counted as NFC).
function Get-NfcReaderMarking($Markings, [string] $Reader) {
    if ($null -eq $Markings -or -not $Markings.Usable) { return $null }
    if ($Markings.NotNfc.Contains($Reader)) { return 'not-nfc' }
    if ($Markings.Nfc.Contains($Reader)) { return 'nfc' }
    return $null
}

# Whether a "+NAME"/"-NAME" entry can name this reader exactly as the runtime reads it back:
# '|' separates entries, trailing spaces and tabs are trimmed, control characters are refused.
# A character past U+FFFF (an emoji) or a lone surrogate is refused too: the unprotected
# runtime passes the markings through JNI's modified UTF-8 (nfc_jni.cc) and PC/SC names
# through standard UTF-8 (pcsc_win.cc), so such a name matches in one runtime and not the other.
function Test-NfcReaderNameMarkable([string] $Name) {
    if ([string]::IsNullOrEmpty($Name) -or $Name.Contains('|')) { return $false }
    if ($Name.EndsWith(' ', [StringComparison]::Ordinal) -or $Name.EndsWith([string][char]9, [StringComparison]::Ordinal)) { return $false }
    foreach ($character in $Name.ToCharArray()) {
        $code = [int]$character
        if ($code -lt 32 -or $code -eq 127 -or $code -eq 0xFEFF -or [char]::IsSurrogate($character)) { return $false }
    }
    return $true
}

# Whether an entry (one segment between line ends and '|') marks this reader, either way.
function Test-NfcReaderEntryFor([string] $Segment, [string] $Reader) {
    $entry = $Segment.Trim([char[]]@([char]' ', [char]9, [char]13))
    # Ordinal, as the runtime compares names: no culture may equate two readers' names.
    return ([string]::Equals($entry, '+' + $Reader, [StringComparison]::Ordinal) -or
        [string]::Equals($entry, '-' + $Reader, [StringComparison]::Ordinal))
}

# The markings text with this reader's entries replaced by one line, "+NAME" or "-NAME". Every
# other line, comment and entry stays as it was and in its order; the new line takes the place
# of the reader's first entry (what came before that entry on its line stays on a line before
# the new one, what came after it on a line after), or is added at the end, so no entry moves
# past another. Each kept line keeps its own line end; the new line, and a line that gains a
# line after it, end as the file does (CRLF when the file has one or ends with a CR, else LF),
# so no CR or LF is left alone. The new line always ends.
function Set-NfcReaderMarkingText([string] $Text, [string] $Reader, [bool] $IsNfc) {
    $eol = if ($Text.Contains("`r`n") -or $Text.EndsWith("`r", [StringComparison]::Ordinal)) { "`r`n" } else { "`n" }
    $sources = $Text.Split([char]10)
    $lines = [System.Collections.Generic.List[object]]::new()
    $insertAt = -1
    for ($index = 0; $index -lt $sources.Length; $index++) {
        $source = $sources[$index]
        $last = $index -eq $sources.Length - 1
        if ($last -and $source.Length -eq 0) { break }
        $cr = $source.EndsWith("`r", [StringComparison]::Ordinal)
        $body = if ($cr) { $source.Substring(0, $source.Length - 1) } else { $source }
        # The last line has no LF: it ends only if a line follows it (a CR alone is dropped).
        $end = if ($last) { '' } elseif ($cr) { "`r`n" } else { "`n" }
        $segments = $body.Split([char]'|')
        $first = -1
        for ($at = 0; $at -lt $segments.Length; $at++) {
            if (Test-NfcReaderEntryFor $segments[$at] $Reader) { $first = $at; break }
        }
        if ($first -lt 0) { $lines.Add(@{ Body = $body; End = $end }); continue }
        if ($insertAt -lt 0) {
            # The reader's first entry: what precedes it stays before the new line, which follows.
            $before = @($segments | Select-Object -First $first) -join '|'
            if ($before.Trim([char[]]@([char]' ', [char]9)).Length -gt 0) { $lines.Add(@{ Body = $before; End = $eol }) }
            $insertAt = $lines.Count
            $segments = @($segments | Select-Object -Skip ($first + 1))
        }
        $kept = @($segments | Where-Object { -not (Test-NfcReaderEntryFor $_ $Reader) })
        $rest = $kept -join '|'
        if ($rest.Trim([char[]]@([char]' ', [char]9)).Length -gt 0) { $lines.Add(@{ Body = $rest; End = $end }) }
    }
    $line = @{ Body = $(if ($IsNfc) { '+' } else { '-' }) + $Reader; End = $eol }
    if ($insertAt -ge 0) { $lines.Insert($insertAt, $line) } else { $lines.Add($line) }
    $output = [Text.StringBuilder]::new()
    for ($index = 0; $index -lt $lines.Count; $index++) {
        $end = $lines[$index].End
        if ($end.Length -eq 0 -and $index -lt $lines.Count - 1) { $end = $eol }
        [void]$output.Append($lines[$index].Body).Append($end)
    }
    return $output.ToString()
}

# The nfc-readers file's new bytes with this reader marked, or why it cannot be:
# 'name' (no entry names it exactly in both runtimes), 'unreadable' (the runtimes may read the
# current file differently), 'full' (the result would pass 4096 bytes as Measure-NfcReaderMarkings
# counts them, or 16 entries) or
# 'others' (removing the reader's extra entries would move another reader's entry into or out
# of the 16 that count, changing that reader's marking). Nothing is cut.
function New-NfcReaderMarkingsContent([byte[]] $Bytes, [string] $Reader, [bool] $IsNfc) {
    if (-not (Test-NfcReaderNameMarkable $Reader)) { return @{ Error = 'name' } }
    $current = Read-NfcReaderMarkings $Bytes
    if (-not $current.Usable) { return @{ Error = 'unreadable' } }
    $body = [Text.UTF8Encoding]::new($false).GetBytes((Set-NfcReaderMarkingText $current.Text $Reader $IsNfc))
    if ($current.Bom) { $body = [byte[]](@([byte]0xEF, [byte]0xBB, [byte]0xBF) + $body) }
    $wanted = if ($IsNfc) { 'nfc' } else { 'not-nfc' }
    $after = Read-NfcReaderMarkings $body
    if ((Measure-NfcReaderMarkings $body) -gt 4096 -or (Get-NfcReaderMarking $after $Reader) -cne $wanted) {
        return @{ Error = 'full' }
    }
    foreach ($other in @($current.Mentioned) + @($after.Mentioned)) {
        if ($other -ceq $Reader) { continue }
        if ((Get-NfcReaderMarking $current $other) -cne (Get-NfcReaderMarking $after $other)) { return @{ Error = 'others' } }
    }
    return @{ Error = $null; Bytes = $body }
}

# The file's bytes; Plain is false for a link, a directory or a file too large to be read.
function Read-NfcReaderMarkingsFile([string] $Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return @{ Plain = $true; Bytes = [byte[]]@() } }
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.PSIsContainer -or $item.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint) -or $item.Length -gt 4096) {
        return @{ Plain = $false; Bytes = $null }
    }
    return @{ Plain = $true; Bytes = [IO.File]::ReadAllBytes($Path) }
}

# Marks one reader in the nfc-readers file and reads the file back. Error is $null only when
# the file now marks the reader as asked; otherwise one of New-NfcReaderMarkingsContent's
# reasons, 'verify' (the file did not read back so) or 'io' with Message.
function Set-NfcReaderMarking([string] $Path, [string] $Reader, [bool] $IsNfc) {
    $temporary = $Path + '.tmp'
    try {
        $file = Read-NfcReaderMarkingsFile $Path
        if (-not $file.Plain) { return @{ Error = 'unreadable' } }
        $plan = New-NfcReaderMarkingsContent $file.Bytes $Reader $IsNfc
        if ($plan.Error) { return @{ Error = $plan.Error } }
        $directory = Split-Path -Parent $Path
        if (-not (Test-Path -LiteralPath $directory)) { [void](New-Item -ItemType Directory -Path $directory) }
        # The device reads the file as it starts: write a sibling, then move it into place.
        [IO.File]::WriteAllBytes($temporary, $plan.Bytes)
        Move-Item -LiteralPath $temporary -Destination $Path -Force
        $written = Read-NfcReaderMarkingsFile $Path
        $wanted = if ($IsNfc) { 'nfc' } else { 'not-nfc' }
        if (-not $written.Plain -or (Get-NfcReaderMarking (Read-NfcReaderMarkings $written.Bytes) $Reader) -cne $wanted) {
            return @{ Error = 'verify' }
        }
        return @{ Error = $null }
    } catch {
        if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary -Force -ErrorAction SilentlyContinue }
        return @{ Error = 'io'; Message = $_.Exception.Message }
    }
}

# A hint for the user, never a marking: the reader's name says contactless (the words
# nfc_reader.cc's HasContactlessName looks for), or the card on it has the ATR only a
# contactless reader builds (PC/SC Part 3: 3B 8n 80 01, n historical bytes, TCK).
function Test-NfcReaderLooksContactless([string] $Name, [byte[]] $Atr) {
    $words = @([regex]::Matches([string]$Name, '[A-Za-z0-9]+') | ForEach-Object { $_.Value.ToLowerInvariant() })
    if ($words -notcontains 'sam' -and ($words -contains 'contactless' -or $words -contains 'picc' -or
            $words -contains 'nfc' -or $words -contains 'cl')) { return $true }
    if ($null -eq $Atr -or $Atr.Length -lt 5 -or $Atr[0] -ne 0x3B -or ($Atr[1] -band 0xF0) -ne 0x80 -or
            $Atr[2] -ne 0x80 -or $Atr[3] -ne 0x01 -or $Atr.Length -ne 5 + ($Atr[1] -band 0x0F)) { return $false }
    $check = 0
    for ($index = 1; $index -lt $Atr.Length; $index++) { $check = $check -bxor $Atr[$index] }
    return ($check -eq 0)
}

# Status 0 with the readers (none when the Smart Card service is not running), else the
# PC/SC error, or -1 without the native helper (or when it fails). Read-only
# (gesher-panel-native.ps1).
function Get-NfcReaderObservations {
    $observer = 'Gesher.PanelSmartCardReaders' -as [type]
    if ($null -eq $observer) { return @{ Status = -1; Readers = @() } }
    $observation = $observer::Observe()
    return @{ Status = [int]$observation.Status; Readers = @($observation.Readers) }
}

$script:NfcReadersFile = Join-Path $root 'nfc-readers'
$script:NfcReaderOffered = $false
$nfcReadersList = $window.FindName('NfcReadersList')
$nfcReadersNote = $window.FindName('NfcReadersNote')

# 'unknown': the file cannot be read reliably, so the runtimes may read it differently.
function Get-NfcReaderStateText([string] $State) {
    if ($State -ceq 'nfc') { return Get-GesherText 'cp_nfc_state_nfc' }
    if ($State -ceq 'not-nfc') { return Get-GesherText 'cp_nfc_state_not_nfc' }
    if ($State -ceq 'unknown') { return Get-GesherText 'cp_nfc_state_unknown' }
    return Get-GesherText 'cp_nfc_state_unmarked'
}

# The user's choice for one reader: $true (the PC's NFC reader), $false (not NFC) or $null
# (Not now, Escape or Enter: nothing is written). No answer is preselected.
function Show-NfcReaderDialog([string] $Reader, [string] $State, [bool] $Offer) {
    $message = Get-GesherText 'cp_nfc_question'
    if ($Offer) { $message = (Get-GesherText 'cp_nfc_offer_hint') + "`n`n" + $message }
    $detail = Get-GesherText 'cp_nfc_detail'
    if (-not $Offer) { $detail = (Get-GesherText 'cp_nfc_current' @(Get-NfcReaderStateText $State)) + "`n`n" + $detail }
    $choice = Show-ModernConfirmDialog -Title (Get-GesherText 'cp_nfc_title') -SubTitle $Reader `
        -Message $message -Detail $detail -ConfirmText (Get-GesherText 'cp_nfc_use') `
        -AlternativeText (Get-GesherText 'cp_nfc_not_nfc') -CancelText (Get-GesherText 'cp_nfc_not_now') -CancelIsDefault
    if ($choice -ceq 'confirm') { return $true }
    if ($choice -ceq 'alternative') { return $false }
    return $null
}

# Writes the user's choice; says so only once the file reads back with it.
function Set-PanelNfcReaderMarking([string] $Reader, [bool] $IsNfc) {
    $result = Set-NfcReaderMarking $script:NfcReadersFile $Reader $IsNfc
    if (-not $result.Error) {
        $statusMessage.Text = Get-GesherText $(if ($IsNfc) { 'cp_nfc_saved_nfc' } else { 'cp_nfc_saved_not_nfc' }) @($Reader)
        return
    }
    Write-PanelLog "nfc-readers: $($result.Error) $($result.Message)"
    $reason = switch ($result.Error) {
        'name' { Get-GesherText 'cp_nfc_error_name' }
        'unreadable' { Get-GesherText 'cp_nfc_error_unreadable' }
        'full' { Get-GesherText 'cp_nfc_error_full' }
        'others' { Get-GesherText 'cp_nfc_error_others' }
        'verify' { Get-GesherText 'cp_nfc_error_verify' }
        default { [string]$result.Message }
    }
    Show-ModernMessageDialog -Title (Get-GesherText 'cp_nfc_title') -Message (Get-GesherText 'cp_nfc_failed' @($reason)) -IsError $true
}

# Usable is false, and no marking is shown, when the file cannot be read reliably.
function Read-PanelNfcReaderMarkings {
    try {
        $file = Read-NfcReaderMarkingsFile $script:NfcReadersFile
        if (-not $file.Plain) { return @{ Usable = $false } }
        return Read-NfcReaderMarkings $file.Bytes
    } catch {
        Write-PanelLog "nfc-readers: $($_.Exception.Message)"
        return @{ Usable = $false }
    }
}

# The Change button: a file that cannot be read reliably is not rewritten, so no dialog asks.
function Invoke-NfcReaderChange([string] $Reader) {
    try {
        $markings = Read-PanelNfcReaderMarkings
        if (-not $markings.Usable) {
            Show-ModernMessageDialog -Title (Get-GesherText 'cp_nfc_title') -Message (Get-GesherText 'cp_nfc_file_unreadable') -IsError $true
        } else {
            $use = Show-NfcReaderDialog $Reader (Get-NfcReaderMarking $markings $Reader) $false
            if ($null -ne $use) { Set-PanelNfcReaderMarking $Reader $use }
        }
        Update-NfcReadersView
    } catch { Write-PanelLog "nfc reader: $($_.Exception.Message)" }
}

# What Settings > Device shows for the readers Windows lists (Get-NfcReaderObservations) and the
# markings (Read-PanelNfcReaderMarkings): Note, a line above the list or $null, and Rows, each
# reader's Name, its State text and whether Change is enabled (CanChange: a file that cannot be
# read reliably is not rewritten, and the note says why).
function Get-NfcReadersViewState($Observation, $Markings) {
    $rows = [System.Collections.Generic.List[object]]::new()
    if ($Observation.Status -eq -1) { return @{ Note = Get-GesherText 'cp_nfc_list_unavailable'; Rows = $rows } }
    if ($Observation.Status -ne 0) {
        return @{ Note = Get-GesherText 'cp_nfc_list_failed' @(('0x{0:X8}' -f $Observation.Status)); Rows = $rows }
    }
    if (@($Observation.Readers).Count -eq 0) { return @{ Note = Get-GesherText 'cp_nfc_no_readers'; Rows = $rows } }
    $usable = $null -ne $Markings -and [bool]$Markings.Usable
    $note = if ($usable) { $null } else { Get-GesherText 'cp_nfc_file_unreadable' }
    foreach ($reader in $Observation.Readers) {
        $name = [string]$reader.Name
        if (-not $usable) {
            $state = Get-NfcReaderStateText 'unknown'
        } else {
            $marking = Get-NfcReaderMarking $Markings $name
            $state = Get-NfcReaderStateText $marking
            if ($null -eq $marking -and (Test-NfcReaderLooksContactless $name $reader.Atr)) {
                $state = Get-GesherText 'cp_nfc_state_looks_contactless' @($state)
            }
        }
        $rows.Add(@{ Name = $name; State = $state; CanChange = $usable })
    }
    return @{ Note = $note; Rows = $rows }
}

# The readers Windows lists now, each with the marking that counts for it and a button to change it.
function Update-NfcReadersView {
    if ($null -eq $nfcReadersList) { return }
    $nfcReadersList.Children.Clear()
    $nfcReadersNote.Visibility = 'Collapsed'
    try { $observation = Get-NfcReaderObservations } catch {
        Write-PanelLog "nfc readers: $($_.Exception.Message)"
        $observation = @{ Status = -1; Readers = @() }
    }
    $view = Get-NfcReadersViewState $observation (Read-PanelNfcReaderMarkings)
    if ($null -ne $view.Note) {
        $nfcReadersNote.Text = $view.Note
        $nfcReadersNote.Visibility = 'Visible'
    }
    foreach ($entry in $view.Rows) {
        $name = $entry.Name
        $state = $entry.State
        $row = [System.Windows.Controls.Grid]::new()
        $row.Margin = [System.Windows.Thickness]::new(0, 8, 0, 0)
        [void]$row.ColumnDefinitions.Add([System.Windows.Controls.ColumnDefinition]::new())
        $buttonColumn = [System.Windows.Controls.ColumnDefinition]::new()
        $buttonColumn.Width = [System.Windows.GridLength]::Auto
        [void]$row.ColumnDefinitions.Add($buttonColumn)
        $info = [System.Windows.Controls.StackPanel]::new()
        $info.VerticalAlignment = 'Center'
        $nameText = [System.Windows.Controls.TextBlock]::new()
        $nameText.Text = $name
        $nameText.FontSize = 14
        $nameText.TextWrapping = 'Wrap'
        $nameText.Foreground = $window.TryFindResource('OnSurfaceBrush')
        [void]$info.Children.Add($nameText)
        $stateText = [System.Windows.Controls.TextBlock]::new()
        $stateText.Text = $state
        $stateText.FontSize = 12
        $stateText.TextWrapping = 'Wrap'
        $stateText.Foreground = $window.TryFindResource('DescriptionTextBrush')
        [void]$info.Children.Add($stateText)
        [void]$row.Children.Add($info)
        $button = [System.Windows.Controls.Button]::new()
        $button.Content = Get-GesherText 'cp_nfc_btn_change'
        $button.Tag = $name
        $button.IsEnabled = [bool]$entry.CanChange
        $button.Margin = [System.Windows.Thickness]::new(8, 0, 8, 0)
        $button.VerticalAlignment = 'Center'
        [System.Windows.Automation.AutomationProperties]::SetName($button, (Get-GesherText 'cp_nfc_btn_change') + ': ' + $name)
        [System.Windows.Controls.Grid]::SetColumn($button, 1)
        $button.Add_Click({ param($sender, $e) Invoke-NfcReaderChange ([string]$sender.Tag) })
        [void]$row.Children.Add($button)
        [void]$nfcReadersList.Children.Add($row)
    }
}

# Once per Control Center start, shortly after the window appears and only while the window
# is active with nothing open over it (App info, a busy action, a dialog, or a file picker,
# which leaves the window inactive without owning a WPF window; until then the timer asks
# again): one reader Windows lists that the file does not mention (+ or -) and that looks
# contactless is offered. The reader is offered only where "Not NFC" can be saved, so a
# refusal is not asked again; closing the dialog writes nothing and it may be offered next time.
function Invoke-NfcReaderOffer {
    if ($script:NfcReaderOffered) { return }
    if ($script:InlineAppInfoState -or $script:IsBusy -or -not $window.IsVisible -or -not $window.IsActive -or
            $window.OwnedWindows.Count -gt 0) { return }
    $script:NfcReaderOffered = $true
    try {
        $observation = Get-NfcReaderObservations
        if ($observation.Status -ne 0) { return }
        $file = Read-NfcReaderMarkingsFile $script:NfcReadersFile
        if (-not $file.Plain) { return }
        $markings = Read-NfcReaderMarkings $file.Bytes
        if (-not $markings.Usable) { return }
        foreach ($reader in $observation.Readers) {
            $name = [string]$reader.Name
            if ($markings.Mentioned.Contains($name) -or -not (Test-NfcReaderLooksContactless $name $reader.Atr)) { continue }
            if ((New-NfcReaderMarkingsContent $file.Bytes $name $false).Error) { continue }
            $use = Show-NfcReaderDialog $name $null $true
            if ($null -ne $use) {
                Set-PanelNfcReaderMarking $name $use
                # Settings > Device may be open behind the dialog: show the new marking there.
                if ($null -ne $nfcReadersList -and $nfcReadersList.IsVisible) { Update-NfcReadersView }
            }
            return
        }
    } catch { Write-PanelLog "nfc reader offer: $($_.Exception.Message)" }
}

($window.FindName('AndroidDeviceCard')).Add_IsVisibleChanged({
    param($sender, $e)
    if (-not [bool]$e.NewValue) { return }
    try { Update-NfcReadersView } catch { Write-PanelLog "nfc readers: $($_.Exception.Message)" }
})
$script:NfcReaderOfferTimer = [System.Windows.Threading.DispatcherTimer]::new()
$script:NfcReaderOfferTimer.Interval = [TimeSpan]::FromSeconds(2)
# Ticks until the offer could be made (the window active with nothing over it), then stops.
$script:NfcReaderOfferTimer.Add_Tick({
    Invoke-NfcReaderOffer
    if ($script:NfcReaderOffered) { $script:NfcReaderOfferTimer.Stop() }
})
$window.Add_ContentRendered({ $script:NfcReaderOfferTimer.Start() })
