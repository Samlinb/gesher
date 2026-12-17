# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# The Control Center's NFC reader markings (gesher-panel-nfc.ps1; docs/devices.md, "NFC reader
# mode"): the nfc-readers file is read as the runtime reads it (nfc_session.cc
# ParseReaderMarkings and the protected runtime's NfcReaderMarkings), a marking replaces only
# that reader's entries and keeps everything else, nothing is cut to fit, the file reads back
# with the marking before success is reported, and the offer marks nothing without the user's
# answer. Production functions run against a temporary file; only the reader list (PC/SC) and
# the dialogs are stand-ins. Run by CameraImagePickerChecks.ps1.
param([string] $PanelPath = (Join-Path $PSScriptRoot '../../../tools/package/gesher-control-panel.ps1'))

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ControlCenterSource.ps1')
$tokens = $null; $errors = $null
$ast = [Management.Automation.Language.Parser]::ParseInput((Get-ControlCenterSource ([IO.Path]::GetFullPath($PanelPath))), [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw ($errors | Out-String) }
foreach ($name in 'Measure-NfcReaderMarkings', 'Read-NfcReaderMarkings', 'Get-NfcReaderMarking', 'Test-NfcReaderNameMarkable', 'Test-NfcReaderEntryFor',
        'Set-NfcReaderMarkingText', 'New-NfcReaderMarkingsContent', 'Read-NfcReaderMarkingsFile', 'Set-NfcReaderMarking',
        'Test-NfcReaderLooksContactless', 'Get-NfcReaderStateText', 'Show-NfcReaderDialog', 'Set-PanelNfcReaderMarking',
        'Read-PanelNfcReaderMarkings', 'Invoke-NfcReaderChange', 'Invoke-NfcReaderOffer', 'Get-NfcReadersViewState') {
    $definition = @($ast.FindAll({ param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $name
    }, $false))
    if ($definition.Count -ne 1) { throw "Expected one production function: $name" }
    . ([scriptblock]::Create($definition[0].Extent.Text))
}

$checks = 0
function Assert-Nfc([bool] $condition, [string] $message) {
    if (-not $condition) { throw "FAIL: $message" }
    $script:checks++
}
function Get-Utf8([string] $text) { return ,([Text.UTF8Encoding]::new($false).GetBytes($text)) }
function Get-Text([byte[]] $bytes) { return [Text.UTF8Encoding]::new($false).GetString($bytes) }
function Get-Marking([string] $text, [string] $reader) { return Get-NfcReaderMarking (Read-NfcReaderMarkings (Get-Utf8 $text)) $reader }
function Get-Edited([string] $text, [string] $reader, [bool] $isNfc) {
    $plan = New-NfcReaderMarkingsContent (Get-Utf8 $text) $reader $isNfc
    if ($plan.Error) { return 'error:' + $plan.Error }
    return Get-Text $plan.Bytes
}
$lf = "`n"; $crlf = "`r`n"; $tab = [string][char]9

# Reading, as the runtime does.
$empty = Read-NfcReaderMarkings ([byte[]]@())
Assert-Nfc ($empty.Usable -and $empty.Nfc.Count -eq 0 -and $empty.NotNfc.Count -eq 0) 'An empty or missing file marks nothing and is usable'
Assert-Nfc ((Get-Marking "+A${lf}-B${lf}" 'A') -ceq 'nfc' -and (Get-Marking "+A${lf}-B${lf}" 'B') -ceq 'not-nfc') '+ marks NFC and - marks not NFC'
Assert-Nfc ($null -eq (Get-Marking "+A${lf}" 'C')) 'An unmentioned reader has no marking'
Assert-Nfc ((Get-Marking "+A${lf}-A${lf}" 'A') -ceq 'not-nfc' -and (Get-Marking "-A${lf}+A${lf}" 'A') -ceq 'not-nfc') '- wins over + for the same reader'
Assert-Nfc ((Get-Marking "  +A  | -B ${lf}" 'A') -ceq 'nfc' -and (Get-Marking "  +A  | -B ${lf}" 'B') -ceq 'not-nfc') "Entries are separated by '|' and trimmed"
Assert-Nfc ((Get-Marking "+A${crlf}-B${crlf}" 'A') -ceq 'nfc' -and (Get-Marking "+A${crlf}-B${crlf}" 'B') -ceq 'not-nfc') 'CRLF line ends are read'
Assert-Nfc ($null -eq (Get-Marking "+a${lf}" 'A')) 'Names match exactly, case included'
Assert-Nfc ($null -eq (Get-Marking "+A${tab}${lf}" 'A')) 'A tab makes the protected runtime read no marking, so none is shown'
Assert-Nfc ($null -eq (Get-Marking "+A`rB${lf}" 'AB') -and -not (Read-NfcReaderMarkings (Get-Utf8 "+A`rB${lf}")).Usable) 'A CR inside a line is refused'
$bom = [byte[]](@([byte]0xEF, [byte]0xBB, [byte]0xBF) + (Get-Utf8 "+A${lf}"))
$withBom = Read-NfcReaderMarkings $bom
Assert-Nfc ($withBom.Bom -and (Get-NfcReaderMarking $withBom 'A') -ceq 'nfc') 'A leading byte order mark is read and remembered'
Assert-Nfc (-not (Read-NfcReaderMarkings (Get-Utf8 ("+A${lf}" + [char]0xFEFF + "+B${lf}"))).Usable) 'A byte order mark past the start is refused'
Assert-Nfc (-not (Read-NfcReaderMarkings ([byte[]]@(0x2B, 0x41, 0xC3, 0x28))).Usable) 'Invalid UTF-8 marks nothing'
$big = '#' + ('x' * 4100) + "${lf}+A${lf}"
Assert-Nfc (-not (Read-NfcReaderMarkings (Get-Utf8 $big)).Usable -and $null -eq (Get-Marking $big 'A')) 'A file over 4096 bytes marks nothing'
$exact = '#' + ('x' * 4091) + "${lf}+A${lf}"
Assert-Nfc ((Get-Utf8 $exact).Length -eq 4096 -and (Get-Marking $exact 'A') -ceq 'nfc') 'A file of exactly 4096 bytes is read'
# The Java route hands the markings to ParseReaderMarkings in JNI's modified UTF-8, where a
# character past U+FFFF takes 6 bytes, not 4: 20 emoji in a 4095-byte file make it 4135.
$smiley = [string][char]0xD83D + [char]0xDE00
Assert-Nfc ((Measure-NfcReaderMarkings (Get-Utf8 "#${smiley}${lf}")) -eq 8 -and (Measure-NfcReaderMarkings (Get-Utf8 ('#' + [char]0x00E9 + [char]0x20AC))) -eq 6) 'A character past U+FFFF counts 6 bytes; others count their UTF-8 bytes'
$emojiComment = '#' + ($smiley * 20) + ('x' * (4095 - 81 - 4)) + "${lf}+A${lf}"
Assert-Nfc ((Get-Utf8 $emojiComment).Length -eq 4095 -and -not (Read-NfcReaderMarkings (Get-Utf8 $emojiComment)).Usable -and
    $null -eq (Get-Marking $emojiComment 'A')) 'A 4095-byte file with 20 emoji passes the limit as the Java route counts it, so it marks nothing'
$sixteen = (@(1..16 | ForEach-Object { "-R$_" }) -join $lf) + "${lf}+A${lf}"
$capped = Read-NfcReaderMarkings (Get-Utf8 $sixteen)
Assert-Nfc ($null -eq (Get-NfcReaderMarking $capped 'A') -and $capped.Mentioned.Contains('A')) 'Only the first 16 entries count; later ones are still mentioned'
Assert-Nfc ((Get-Marking "# +A${lf}+B${lf}" 'A') -eq $null) 'A comment line is not an entry'

# Names an entry can carry. A character past U+FFFF or a lone surrogate is refused: the
# unprotected runtime's JNI path (modified UTF-8) and PC/SC (UTF-8) would spell it differently.
$emoji = 'Reader ' + [char]0xD83D + [char]0xDE00 + ' 0'
$loneHigh = 'Reader ' + [char]0xD800 + ' 0'
$loneLow = 'Reader ' + [char]0xDC00
foreach ($bad in @('', 'A|B', 'A ', "A${tab}", "A${tab}B", ('A' + [char]0x7F), $emoji, $loneHigh, $loneLow)) {
    Assert-Nfc (-not (Test-NfcReaderNameMarkable $bad)) "Refuses the reader name [$bad]"
    Assert-Nfc ((Get-Edited '' $bad $true) -ceq 'error:name') "Writes nothing for the reader name [$bad]"
}
$accented = 'Lecteur sans contact ' + [char]0x00E9 + ' 0'
foreach ($good in @(' Leading space 0', 'Broadcom Corp Contacted SmartCard 0', $accented)) {
    Assert-Nfc (Test-NfcReaderNameMarkable $good) "Accepts the reader name [$good]"
    Assert-Nfc ((Get-Marking (Get-Edited '' $good $true) $good) -ceq 'nfc') "The reader name [$good] reads back exactly"
}

# Editing keeps every other line, comment and entry in place.
Assert-Nfc ((Get-Edited '' 'A' $true) -ceq "+A${lf}") 'A new file holds one line'
Assert-Nfc ((Get-Edited "# my readers${lf}+Other${lf}" 'A' $true) -ceq "# my readers${lf}+Other${lf}+A${lf}") 'A new reader is added at the end'
Assert-Nfc ((Get-Edited "# c${lf}-A${lf}+B${lf}" 'A' $true) -ceq "# c${lf}+A${lf}+B${lf}") "The reader's line is replaced in place"
Assert-Nfc ((Get-Edited "+A${lf}# x${lf}-A ${lf}" 'A' $false) -ceq "-A${lf}# x${lf}") "Every entry for the reader is replaced by one"
Assert-Nfc ((Get-Edited "+B|-A|+C${lf}" 'A' $true) -ceq "+B${lf}+A${lf}+C${lf}") "Other entries on the reader's line stay, in their order"
Assert-Nfc ((Get-Edited "+B${crlf}" 'A' $false) -ceq "+B${crlf}-A${crlf}") 'CRLF files keep CRLF'
Assert-Nfc ((Get-Edited '+B' 'A' $true) -ceq "+B${lf}+A${lf}") 'A last line without a line end is kept and ended'
Assert-Nfc ((Get-Edited "-A|+X${lf}" 'A' $true) -ceq "+A${lf}+X${lf}" -and (Get-Edited "-A|+X" 'A' $true) -ceq "+A${lf}+X") "An entry after the reader's on its line stays after it"
Assert-Nfc ((Get-Edited "-A|+X${crlf}+B|+A${crlf}" 'A' $true) -ceq "+A${crlf}+X${crlf}+B${crlf}") "The reader's later entries are removed and the rest keeps its order"
Assert-Nfc ((Get-Edited "+B|-A|-A${lf}" 'A' $true) -ceq "+B${lf}+A${lf}") "The reader's other entries on its line are removed"
Assert-Nfc ((Get-Edited "+AB${lf}+A B${lf}" 'A' $false) -ceq "+AB${lf}+A B${lf}-A${lf}") 'Other readers whose names start alike stay'
Assert-Nfc ((Get-Edited '-A' 'A' $true) -ceq "+A${lf}" -and (Get-Edited "-A${lf}+B" 'A' $true) -ceq "+A${lf}+B") 'A last line without a line end is replaced, or kept as it was'

# Line ends: the file's own (CRLF if it has one), and never a CR or LF alone.
Assert-Nfc ((Get-Edited "+B${crlf}+C" 'A' $false) -ceq "+B${crlf}+C${crlf}-A${crlf}") 'A CRLF file without a final line end gains CRLF, not LF'
Assert-Nfc ((Get-Edited "+B${crlf}-A" 'A' $true) -ceq "+B${crlf}+A${crlf}") 'Replacing an unended last line of a CRLF file leaves no CR alone'
Assert-Nfc ((Get-Edited "+B|-A" 'A' $true) -ceq "+B${lf}+A${lf}") "A kept rest of an unended last line is ended before the new line"
Assert-Nfc ((Get-Edited "+B|-A${crlf}" 'A' $true) -ceq "+B${crlf}+A${crlf}") "A kept rest keeps its CRLF and the new line has one"
Assert-Nfc ((Get-Edited "+B`r" 'A' $true) -ceq "+B${crlf}+A${crlf}") 'A file ending with a CR is ended with CRLF'
Assert-Nfc ((Get-Edited "-A${crlf}+B`r" 'A' $true) -ceq "+A${crlf}+B") 'A CR alone at the end is not kept'
Assert-Nfc ((Get-Edited "+B${crlf}-C${lf}" 'A' $true) -ceq "+B${crlf}-C${lf}+A${crlf}") 'Each kept line keeps its own line end'
foreach ($source in @("+B${crlf}+C", "+B${crlf}-A", "+B|-A", "+B`r", "-A${crlf}+B`r", "x${crlf}-A${crlf}", '')) {
    foreach ($isNfc in $true, $false) {
        $edited = Get-Edited $source 'A' $isNfc
        $alone = [regex]::IsMatch($edited, "`r(?!`n)") -or ($edited.Contains("`r") -and [regex]::IsMatch($edited, "(?<!`r)`n"))
        Assert-Nfc (-not $alone -and (Get-Marking $edited 'A') -ceq $(if ($isNfc) { 'nfc' } else { 'not-nfc' })) "No CR or LF alone after editing [$($source.Replace("`r", '\r').Replace("`n", '\n'))]"
    }
}
$bomPlan = New-NfcReaderMarkingsContent $bom 'B' $false
Assert-Nfc ($null -eq $bomPlan.Error -and $bomPlan.Bytes[0] -eq 0xEF -and $bomPlan.Bytes[1] -eq 0xBB -and $bomPlan.Bytes[2] -eq 0xBF -and
    (Get-Text $bomPlan.Bytes).Substring(1) -ceq "+A${lf}-B${lf}") 'A byte order mark is kept'

# Nothing is cut to fit, and an unreadable file is not rewritten.
$full = (@(1..16 | ForEach-Object { "+R$_" }) -join $lf) + $lf
Assert-Nfc ((Get-Edited $full 'A' $true) -ceq 'error:full') 'A seventeenth entry is refused'
Assert-Nfc ((Get-Marking (Get-Edited $full 'R16' $false) 'R16') -ceq 'not-nfc') 'A reader among the 16 can still change'
$nearlyFull = '#' + ('x' * 4085) + $lf
Assert-Nfc ((Get-Edited $nearlyFull 'Reader name 0' $true) -ceq 'error:full') 'An edit past 4096 bytes is refused'
# 4090 as the Java route counts it (4050 bytes): "+A" fits, "+Reader 0" (4100, 4060 bytes) does not.
$emojiFull = '#' + ($smiley * 20) + ('x' * (4090 - 121 - 1)) + $lf
Assert-Nfc ((Measure-NfcReaderMarkings (Get-Utf8 $emojiFull)) -eq 4090 -and (Read-NfcReaderMarkings (Get-Utf8 $emojiFull)).Usable) 'A file with emoji within the limit is read'
Assert-Nfc ((Get-Edited $emojiFull 'Reader 0' $true) -ceq 'error:full') 'An edit past 4096 bytes as the Java route counts them is refused, though the file stays under 4096 bytes'
Assert-Nfc ((Get-Marking (Get-Edited $emojiFull 'A' $true) 'A') -ceq 'nfc') 'An edit within that limit is written'
Assert-Nfc ((Get-Edited "+A${tab}${lf}" 'B' $true) -ceq 'error:unreadable') 'A file the runtime cannot read is not edited'
foreach ($unreliable in @("+A`r+B${lf}", ('#' + ('x' * 4100) + $lf))) {
    Assert-Nfc ((Get-Edited $unreliable 'B' $true) -ceq 'error:unreadable') 'A file with a CR alone or over 4096 bytes is not edited'
}

# Removing a reader's extra entries must not move another reader into, or out of, the 16
# entries that count: here +X is entry 17 and would become entry 16.
$shifting = "+A${lf}+A${lf}" + (@(1..14 | ForEach-Object { "-R$_" }) -join $lf) + "${lf}+X${lf}"
Assert-Nfc ($null -eq (Get-Marking $shifting 'X') -and (Get-Marking $shifting 'A') -ceq 'nfc') 'X is the seventeenth entry and does not count'
Assert-Nfc ((Get-Edited $shifting 'A' $false) -ceq 'error:others' -and (Get-Edited $shifting 'A' $true) -ceq 'error:others') 'A change that would make another reader count is refused'
$shiftingNot = "-A${lf}-A${lf}" + (@(1..14 | ForEach-Object { "+R$_" }) -join $lf) + "${lf}-R1${lf}"
Assert-Nfc ((Get-Edited $shiftingNot 'A' $true) -ceq 'error:others') 'A change that would make another reader not NFC is refused'
Assert-Nfc ((Get-Marking (Get-Edited "+A${lf}+A${lf}+X${lf}" 'A' $false) 'X') -ceq 'nfc') 'Removing extra entries is fine when no other reader changes'
# The reader's entry first on a line with another: the new entry keeps its place, so +X stays
# the seventeenth entry and the change is no 'full' or 'others' refusal.
$fifteen = (@(1..15 | ForEach-Object { "+R$_" }) -join $lf) + "${lf}-A|+X${lf}"
$editedFifteen = Get-Edited $fifteen 'A' $true
Assert-Nfc ($editedFifteen -ceq ((@(1..15 | ForEach-Object { "+R$_" }) -join $lf) + "${lf}+A${lf}+X${lf}") -and
    (Get-Marking $editedFifteen 'A') -ceq 'nfc' -and $null -eq (Get-Marking $editedFifteen 'X')) 'The sixteenth entry, first on its line, changes in place'

# Name and card hints, never markings.
foreach ($contactless in 'ACS ACR122U PICC Interface 0', 'Identiv uTrust 3700 F CL Reader 0', 'NXP NFC Reader 0', 'SCM Contactless Reader 0') {
    Assert-Nfc (Test-NfcReaderLooksContactless $contactless $null) "The name $contactless looks contactless"
}
foreach ($contact in 'Broadcom Corp Contacted SmartCard 0', 'OMNIKEY 5422CL Smartcard Reader 0', 'ACS ACR1281 PICC SAM 0', 'Generic Smart Card Reader 0') {
    Assert-Nfc (-not (Test-NfcReaderLooksContactless $contact ([byte[]]@()))) "The name $contact alone does not look contactless"
}
$mifare = [byte[]]@(0x3B, 0x8F, 0x80, 0x01, 0x80, 0x4F, 0x0C, 0xA0, 0x00, 0x00, 0x03, 0x06, 0x03, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x6A)
$isoDep = [byte[]]@(0x3B, 0x81, 0x80, 0x01, 0x80, 0x80)
$calypso = [byte[]]@(0x3B, 0x6F, 0x00, 0x00, 0x80, 0x5A, 0x0A, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x82, 0x90, 0x00)
Assert-Nfc (Test-NfcReaderLooksContactless 'Generic Smart Card Reader 0' $mifare) 'A PC/SC Part 3 storage-card ATR looks contactless'
Assert-Nfc (Test-NfcReaderLooksContactless 'Generic Smart Card Reader 0' $isoDep) 'A PC/SC Part 3 ISO-DEP ATR looks contactless'
Assert-Nfc (-not (Test-NfcReaderLooksContactless 'Generic Smart Card Reader 0' $calypso)) 'A Calypso-form ATR, which contact slots present too, is no hint'
Assert-Nfc (-not (Test-NfcReaderLooksContactless 'Generic Smart Card Reader 0' ([byte[]]@(0x3B, 0x81, 0x80, 0x01, 0x80, 0x81)))) 'A Part 3 ATR with a wrong TCK is no hint'

# The dialog: three answers, none preselected.
function Get-GesherText([string] $Key, [object[]] $Values = @()) { return (@($Key) + $Values) -join ' ' }
function Show-ModernConfirmDialog {
    param([string] $Title, [string] $Message, [string] $Detail, [string] $ConfirmText, [string] $CancelText,
        [string] $AlternativeText, [string] $SubTitle, [switch] $CancelIsDefault)
    $script:DialogCalls += @(@{ SubTitle = $SubTitle; Message = $Message; Detail = $Detail; CancelIsDefault = [bool]$CancelIsDefault
        ConfirmText = $ConfirmText; AlternativeText = $AlternativeText; CancelText = $CancelText })
    return $script:DialogAnswer
}
$script:DialogCalls = @()
foreach ($case in @(@('confirm', $true), @('alternative', $false), @($null, $null))) {
    $script:DialogAnswer = $case[0]
    $answer = Show-NfcReaderDialog 'Reader 0' 'not-nfc' $false
    Assert-Nfc ($answer -eq $case[1] -and ($null -eq $answer) -eq ($null -eq $case[1])) "The dialog answer $($case[0]) maps to $($case[1])"
}
$call = $script:DialogCalls[0]
Assert-Nfc ($call.CancelIsDefault -and $call.SubTitle -ceq 'Reader 0' -and $call.ConfirmText -ceq 'cp_nfc_use' -and
    $call.AlternativeText -ceq 'cp_nfc_not_nfc' -and $call.CancelText -ceq 'cp_nfc_not_now') 'Not now is the default answer; the reader is named'
Assert-Nfc ($call.Detail.Contains('cp_nfc_detail') -and $call.Detail.Contains('cp_nfc_current cp_nfc_state_not_nfc')) 'The dialog warns about contact readers and shows the current marking'
Assert-Nfc ((Get-NfcReaderStateText 'unknown') -ceq 'cp_nfc_state_unknown' -and (Get-NfcReaderStateText $null) -ceq 'cp_nfc_state_unmarked') 'A file that cannot be read reliably shows an unknown state, not Not marked'

# Settings > Device: the note and each reader's row.
$viewReaders = @(
    [pscustomobject]@{ Name = 'A'; Atr = [byte[]]@() },
    [pscustomobject]@{ Name = 'B'; Atr = [byte[]]@() },
    [pscustomobject]@{ Name = 'NXP NFC Reader 0'; Atr = [byte[]]@() },
    [pscustomobject]@{ Name = 'Generic Smart Card Reader 0'; Atr = $null })
function Get-View($status, $readers, $markings) { return Get-NfcReadersViewState @{ Status = $status; Readers = $readers } $markings }
$usableMarkings = Read-NfcReaderMarkings (Get-Utf8 "+A${lf}-B${lf}")
foreach ($case in @(@(-1, 'cp_nfc_list_unavailable'), @(-2146435043, 'cp_nfc_list_failed 0x8010001D'))) {
    $view = Get-View $case[0] $viewReaders $usableMarkings
    Assert-Nfc ($view.Note -ceq $case[1] -and $view.Rows.Count -eq 0) "Status $($case[0]) shows $($case[1]) and no reader"
}
$view = Get-View 0 @() $usableMarkings
Assert-Nfc ($view.Note -ceq 'cp_nfc_no_readers' -and $view.Rows.Count -eq 0) 'No reader listed shows that note'
$view = Get-View 0 $viewReaders $usableMarkings
Assert-Nfc ($null -eq $view.Note -and $view.Rows.Count -eq 4 -and @($view.Rows | Where-Object { -not $_.CanChange }).Count -eq 0) 'A usable file shows no note and every reader can change'
Assert-Nfc ($view.Rows[0].Name -ceq 'A' -and $view.Rows[0].State -ceq 'cp_nfc_state_nfc' -and $view.Rows[1].State -ceq 'cp_nfc_state_not_nfc' -and
    $view.Rows[2].State -ceq 'cp_nfc_state_looks_contactless cp_nfc_state_unmarked' -and $view.Rows[3].State -ceq 'cp_nfc_state_unmarked') 'Each reader shows its marking, and an unmarked one that looks contactless says so'
foreach ($unusable in @((Read-NfcReaderMarkings (Get-Utf8 "+A${tab}${lf}")), @{ Usable = $false }, $null)) {
    $view = Get-View 0 $viewReaders $unusable
    Assert-Nfc ($view.Note -ceq 'cp_nfc_file_unreadable' -and $view.Rows.Count -eq 4 -and
        @($view.Rows | Where-Object { $_.State -cne 'cp_nfc_state_unknown' -or $_.CanChange }).Count -eq 0) 'An unreliable file shows its note, every marking as unknown, and no Change'
}

# The panel writes the file and reports success only once it reads back so.
$tempRoot = Join-Path ([IO.Path]::GetTempPath()) ('gesher-nfc-markings-ps-' + [guid]::NewGuid().ToString('N'))
try {
    $null = New-Item -ItemType Directory -Path $tempRoot -Force
    $path = Join-Path $tempRoot 'profile/nfc-readers'
    $result = Set-NfcReaderMarking $path 'ACS ACR122U PICC Interface 0' $true
    Assert-Nfc ($null -eq $result.Error -and (Get-Text ([IO.File]::ReadAllBytes($path))) -ceq "+ACS ACR122U PICC Interface 0${lf}") 'The file and its directory are created with the marking'
    [IO.File]::WriteAllText($path, "# Hand-written${crlf}+ACS ACR122U PICC Interface 0${crlf}-Other 0${crlf}", [Text.UTF8Encoding]::new($false))
    $result = Set-NfcReaderMarking $path 'ACS ACR122U PICC Interface 0' $false
    Assert-Nfc ($null -eq $result.Error -and (Get-Text ([IO.File]::ReadAllBytes($path))) -ceq "# Hand-written${crlf}-ACS ACR122U PICC Interface 0${crlf}-Other 0${crlf}") 'Unmarking writes - in place and keeps the rest'
    Assert-Nfc (-not (Test-Path -LiteralPath ($path + '.tmp'))) 'No temporary file is left'
    [IO.File]::WriteAllText($path, $full)
    $result = Set-NfcReaderMarking $path 'A' $true
    Assert-Nfc ($result.Error -ceq 'full' -and [IO.File]::ReadAllText($path) -ceq $full) 'A refused marking leaves the file as it was'
    $folder = Join-Path $tempRoot 'folder/nfc-readers'
    $null = New-Item -ItemType Directory -Path $folder -Force
    Assert-Nfc ((Set-NfcReaderMarking $folder 'A' $true).Error -ceq 'unreadable') 'A directory in place of the file is not replaced'

    # The panel: success only after the read-back, failures said in a dialog.
    $script:NfcReadersFile = Join-Path $tempRoot 'panel/nfc-readers'
    $statusMessage = [pscustomobject]@{ Text = '' }
    $script:Messages = @()
    function Show-ModernMessageDialog([string] $Title, [string] $Message, [bool] $IsError) { $script:Messages += $Message }
    function Write-PanelLog([string] $message) { }
    Set-PanelNfcReaderMarking 'Reader 0' $true
    Assert-Nfc ($statusMessage.Text -ceq 'cp_nfc_saved_nfc Reader 0' -and $script:Messages.Count -eq 0) 'A saved marking is reported once written'
    $statusMessage.Text = ''
    Set-PanelNfcReaderMarking 'Reader|0' $true
    Assert-Nfc ($statusMessage.Text -ceq '' -and $script:Messages.Count -eq 1 -and $script:Messages[0] -ceq 'cp_nfc_failed cp_nfc_error_name') 'A refused marking is reported as not saved'
    $script:Messages = @()
    Set-PanelNfcReaderMarking $emoji $true
    Assert-Nfc ($statusMessage.Text -ceq '' -and $script:Messages.Count -eq 1 -and $script:Messages[0] -ceq 'cp_nfc_failed cp_nfc_error_name') 'A name with an emoji is refused as a name, not as a full file'

    # Change on a file that cannot be read reliably: no dialog, nothing written, the reason said.
    $script:ViewUpdates = 0
    function Update-NfcReadersView { $script:ViewUpdates++ }
    $unreliableText = "+Reader 0${tab}${lf}"
    [IO.File]::WriteAllText($script:NfcReadersFile, $unreliableText)
    $script:Messages = @()
    $script:DialogCalls = @()
    Invoke-NfcReaderChange 'Reader 0'
    Assert-Nfc ($script:DialogCalls.Count -eq 0 -and $script:Messages.Count -eq 1 -and $script:Messages[0] -ceq 'cp_nfc_file_unreadable' -and
        [IO.File]::ReadAllText($script:NfcReadersFile) -ceq $unreliableText -and $script:ViewUpdates -eq 1) 'Change on an unreliable file asks nothing and writes nothing'
    Assert-Nfc (-not (Read-PanelNfcReaderMarkings).Usable) 'An unreliable file is read as unusable, so no marking is shown'

    # The offer: once per start, only for an unmentioned reader that looks contactless, and
    # only the user's answer writes.
    Remove-Item -LiteralPath $script:NfcReadersFile -Force
    $window = [pscustomobject]@{ IsVisible = $true; IsActive = $true; OwnedWindows = @() }
    # Settings > Device is open behind the offer.
    $nfcReadersList = [pscustomobject]@{ IsVisible = $true }
    $script:ViewUpdates = 0
    $script:IsBusy = $false
    $script:InlineAppInfoState = $null
    $script:Observation = @{ Status = 0; Readers = @(
        [pscustomobject]@{ Name = 'Broadcom Corp Contacted SmartCard 0'; Atr = [byte[]]@() },
        [pscustomobject]@{ Name = 'ACS ACR122U PICC Interface 0'; Atr = [byte[]]@() },
        [pscustomobject]@{ Name = 'Generic Smart Card Reader 0'; Atr = $isoDep }) }
    function Get-NfcReaderObservations { return $script:Observation }
    function Invoke-Offer($answer) {
        $script:NfcReaderOffered = $false
        $script:DialogCalls = @()
        $script:DialogAnswer = $answer
        Invoke-NfcReaderOffer
    }
    Invoke-Offer $null
    Assert-Nfc ($script:DialogCalls.Count -eq 1 -and $script:DialogCalls[0].SubTitle -ceq 'ACS ACR122U PICC Interface 0' -and
        $script:DialogCalls[0].Message.StartsWith('cp_nfc_offer_hint')) 'One reader that looks contactless is offered, as a guess'
    Assert-Nfc (-not (Test-Path -LiteralPath $script:NfcReadersFile) -and $script:ViewUpdates -eq 0) 'Closing the offer writes nothing'
    $script:DialogCalls = @()
    Invoke-NfcReaderOffer
    Assert-Nfc ($script:DialogCalls.Count -eq 0) 'The offer is made at most once per Control Center start'
    Invoke-Offer 'alternative'
    Assert-Nfc ((Get-Text ([IO.File]::ReadAllBytes($script:NfcReadersFile))) -ceq "-ACS ACR122U PICC Interface 0${lf}") 'Not NFC writes a - line'
    Assert-Nfc ($script:ViewUpdates -eq 1) 'A marking saved from the offer refreshes the visible Settings > Device list'
    Invoke-Offer 'confirm'
    Assert-Nfc ($script:DialogCalls.Count -eq 1 -and $script:DialogCalls[0].SubTitle -ceq 'Generic Smart Card Reader 0') 'A reader marked not NFC is not offered again; the next one is'
    Assert-Nfc ((Get-Text ([IO.File]::ReadAllBytes($script:NfcReadersFile))) -ceq "-ACS ACR122U PICC Interface 0${lf}+Generic Smart Card Reader 0${lf}") 'Use as NFC reader writes a + line'
    Invoke-Offer 'confirm'
    Assert-Nfc ($script:DialogCalls.Count -eq 0) 'Marked readers are not offered; a reader with no hint never is'
    Remove-Item -LiteralPath $script:NfcReadersFile -Force
    $script:InlineAppInfoState = [pscustomobject]@{ Destination = 'device' }
    Invoke-Offer 'confirm'
    Assert-Nfc ($script:DialogCalls.Count -eq 0 -and -not $script:NfcReaderOffered) 'Nothing is offered over App info; the offer waits'
    $script:InlineAppInfoState = $null
    $window.OwnedWindows = @('another dialog')
    Invoke-Offer 'confirm'
    Assert-Nfc ($script:DialogCalls.Count -eq 0 -and -not $script:NfcReaderOffered) 'Nothing is offered over another dialog; the offer waits'
    $window.OwnedWindows = @()
    # A file picker (Win32) leaves the window inactive without owning a WPF window.
    $window.IsActive = $false
    Invoke-Offer $null
    Assert-Nfc ($script:DialogCalls.Count -eq 0 -and -not $script:NfcReaderOffered) 'Nothing is offered while the window is inactive; the offer waits'
    $window.IsActive = $true
    Invoke-NfcReaderOffer
    Assert-Nfc ($script:DialogCalls.Count -eq 1 -and $script:NfcReaderOffered) 'The waiting offer is made once the window is active again'
    Invoke-NfcReaderOffer
    Assert-Nfc ($script:DialogCalls.Count -eq 1) 'Still at most once per start'
    [IO.File]::WriteAllText($script:NfcReadersFile, $unreliableText)
    Invoke-Offer 'confirm'
    Assert-Nfc ($script:DialogCalls.Count -eq 0 -and [IO.File]::ReadAllText($script:NfcReadersFile) -ceq $unreliableText) 'Nothing is offered or written while the file cannot be read reliably'
    Remove-Item -LiteralPath $script:NfcReadersFile -Force
    $script:Observation = @{ Status = -2146435043; Readers = @() }
    Invoke-Offer 'confirm'
    Assert-Nfc ($script:DialogCalls.Count -eq 0) 'Nothing is offered when the readers cannot be listed'
    $script:Observation = @{ Status = 0; Readers = @([pscustomobject]@{ Name = 'NXP NFC Reader 0'; Atr = [byte[]]@() }) }
    [IO.File]::WriteAllText($script:NfcReadersFile, $full)
    Invoke-Offer 'confirm'
    Assert-Nfc ($script:DialogCalls.Count -eq 0 -and [IO.File]::ReadAllText($script:NfcReadersFile) -ceq $full) 'A reader is not offered when its answer could not be saved'
    Assert-Nfc (-not (Test-Path -LiteralPath (Join-Path $tempRoot 'panel/nfc-readers.tmp'))) 'The offer leaves no temporary file'

    Write-Host "PASS: Control Center NFC reader markings ($checks checks)"
} finally {
    $resolvedTemp = [IO.Path]::GetFullPath($tempRoot)
    $tempPrefix = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd('\') + '\'
    if ($resolvedTemp.StartsWith($tempPrefix, [StringComparison]::OrdinalIgnoreCase) -and (Test-Path -LiteralPath $resolvedTemp)) {
        Remove-Item -LiteralPath $resolvedTemp -Recurse -Force
    }
}
