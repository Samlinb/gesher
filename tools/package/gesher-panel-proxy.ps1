# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Gesher's proxy settings (proxy.properties, ProxySetting.java): reading, saving, the editor and its dialog.
# Dot-sourced by gesher-control-panel.ps1, so it shares the panel's script scope.

# A proxy setting as ProxySetting.parse saves it: 'direct', 'windows', host:port (HTTP),
# or socks5://host:port. SOCKS aliases have strict endpoint syntax and default port 1080.
# The existing HTTP port is read as Integer.parseInt reads it (a sign, then decimal
# digits of any script) so that accepted HTTP settings are shown and saved unchanged.
function ConvertTo-ProxyValue([string] $value) {
    if ($null -eq $value) { return $null }
    # String.trim: every character up to U+0020.
    $v = $value.Trim([char[]](0..32))
    $lower = $v.ToLowerInvariant()
    # Ordinal, as String.equals: -in and -eq would ignore characters such as a soft hyphen.
    if ([Array]::IndexOf([string[]]@('direct', 'none', 'off'), $lower) -ge 0) { return 'direct' }
    if ([Array]::IndexOf([string[]]@('windows', 'default'), $lower) -ge 0) { return 'windows' }
    foreach ($prefix in 'socks5://', 'socks://', 'socks5=', 'socks=') {
        if (-not $lower.StartsWith($prefix, [StringComparison]::Ordinal)) { continue }
        $v = $v.Substring($prefix.Length)
        if ($v.EndsWith('/', [StringComparison]::Ordinal)) { $v = $v.Substring(0, $v.Length - 1) }
        $digits = $null
        if ($v.StartsWith('[', [StringComparison]::Ordinal)) {
            $close = $v.IndexOf(']')
            if ($close -lt 0) { return $null }
            $hostName = $v.Substring(0, $close + 1)
            if ($close + 1 -lt $v.Length) {
                if ($v[$close + 1] -ne [char]':') { return $null }
                $digits = $v.Substring($close + 2)
            }
            if ($hostName -cnotmatch '\A\[[0-9A-Fa-f:.]+\]\z') { return $null }
            $ip = $null
            if (-not [Net.IPAddress]::TryParse($hostName.Substring(1, $hostName.Length - 2), [ref]$ip) -or
                    $ip.AddressFamily -ne [Net.Sockets.AddressFamily]::InterNetworkV6) { return $null }
        } else {
            $colon = $v.IndexOf(':')
            $hostName = if ($colon -lt 0) { $v } else { $v.Substring(0, $colon) }
            if ($colon -ge 0) { $digits = $v.Substring($colon + 1) }
            if (-not $hostName -or $hostName.Length -gt 253) { return $null }
            $name = if ($hostName.EndsWith('.', [StringComparison]::Ordinal)) { $hostName.Substring(0, $hostName.Length - 1) } else { $hostName }
            foreach ($label in $name.Split('.')) {
                if ($label -cnotmatch '\A[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?\z') { return $null }
            }
            if ($name -cmatch '\A[0-9]+(?:\.[0-9]+){3}\z') {
                foreach ($octet in $name.Split('.')) {
                    [long] $number = 0
                    foreach ($digit in $octet.ToCharArray()) {
                        $number = $number * 10 + ([int]$digit - [int][char]'0')
                        if ($number -gt 255) { return $null }
                    }
                }
            }
        }
        [int] $port = 1080
        if ($null -ne $digits) {
            if ($digits -cnotmatch '\A[0-9]+\z') { return $null }
            $port = 0
            foreach ($digit in $digits.ToCharArray()) {
                $port = $port * 10 + ([int]$digit - [int][char]'0')
                if ($port -gt 65535) { return $null }
            }
            if ($port -lt 1) { return $null }
        }
        return "socks5://${hostName}:$port"
    }
    if ($lower.StartsWith('http://', [StringComparison]::Ordinal)) { $v = $v.Substring(7) }
    if ($v.EndsWith('/', [StringComparison]::Ordinal)) { $v = $v.Substring(0, $v.Length - 1) }
    $colon = $v.LastIndexOf(':')
    if ($colon -le 0 -or $colon -eq $v.Length - 1) { return $null }
    $hostName = $v.Substring(0, $colon)
    if ($hostName -cnotmatch '\A(?:[A-Za-z0-9.\-]+|\[[0-9A-Fa-f:.]+\])\z') { return $null }
    $digits = $v.Substring($colon + 1)
    $start = 0; $negative = $false
    if ($digits[0] -eq [char]'+' -or $digits[0] -eq [char]'-') { $negative = $digits[0] -eq [char]'-'; $start = 1 }
    if ($start -ge $digits.Length) { return $null }
    [long] $port = 0
    for ($i = $start; $i -lt $digits.Length; $i++) {
        if (-not [char]::IsDigit($digits[$i])) { return $null }
        $port = $port * 10 + [long][char]::GetNumericValue($digits[$i])
        if ($port -gt 2147483648) { return $null }   # Integer.parseInt overflows
    }
    if ($negative) { $port = -$port }
    if ($port -lt 1 -or $port -gt 65535) { return $null }
    return $v
}

# proxy.properties as java.util.Properties.load reads it (ISO 8859-1, logical lines with
# '\' continuations, '#'/'!' comments, key/value escapes): its natural lines and, for each
# key/value line, the decoded key and value and the natural lines it spans.
function Read-ProxyProperties {
    $result = @{ Lines = [System.Collections.Generic.List[string]]::new(); Entries = [System.Collections.Generic.List[object]]::new(); Malformed = $false }
    if (-not (Test-Path -LiteralPath $script:ProxyFile)) { return $result }
    # Every byte as one ISO 8859-1 character, as Properties.load(InputStream): ReadAllText
    # would drop a UTF-8 byte order mark that Java reads as part of the first key.
    $text = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($script:ProxyFile))
    foreach ($line in [regex]::Split($text, '\r\n|\r|\n')) { $result.Lines.Add($line) }
    if ($text.Length -gt 0 -and $text[$text.Length - 1] -in [char]"`n", [char]"`r") { $result.Lines.RemoveAt($result.Lines.Count - 1) }
    $blank = [char[]]@(' ', "`t", "`f")
    $i = 0
    while ($i -lt $result.Lines.Count) {
        $first = $i
        $logical = $result.Lines[$i].TrimStart($blank)
        $i++
        if ($logical.Length -eq 0 -or $logical[0] -in [char]'#', [char]'!') { continue }
        # A line ending in an odd number of backslashes continues on the next natural line.
        while (([regex]::Match($logical, '\\*\z').Length % 2) -eq 1) {
            $logical = $logical.Substring(0, $logical.Length - 1)
            if ($i -ge $result.Lines.Count) { break }
            $logical += $result.Lines[$i].TrimStart($blank)
            $i++
        }
        $keyEnd = 0; $escaped = $false
        while ($keyEnd -lt $logical.Length) {
            $c = $logical[$keyEnd]
            if (-not $escaped -and ($c -in [char]'=', [char]':', [char]' ', [char]"`t", [char]"`f")) { break }
            $escaped = (-not $escaped) -and $c -eq [char]'\'
            $keyEnd++
        }
        $valueStart = $keyEnd
        while ($valueStart -lt $logical.Length -and $logical[$valueStart] -in $blank) { $valueStart++ }
        if ($valueStart -lt $logical.Length -and $logical[$valueStart] -in [char]'=', [char]':') { $valueStart++ }
        while ($valueStart -lt $logical.Length -and $logical[$valueStart] -in $blank) { $valueStart++ }
        # Properties.load throws on a \u escape without four hex digits (IllegalArgumentException):
        # ProxySetting.load then has no settings at all, and save does not replace the file.
        foreach ($escape in [regex]::Matches($logical, '\\(u[0-9A-Fa-f]{4}|.)')) {
            if ($escape.Groups[1].Value -ceq 'u') { $result.Malformed = $true }
        }
        $result.Entries.Add([pscustomobject]@{
            Key = ConvertFrom-PropertiesEscapes $logical.Substring(0, $keyEnd)
            Value = ConvertFrom-PropertiesEscapes $logical.Substring($valueStart)
            First = $first; Count = $i - $first
        })
    }
    return $result
}

function ConvertFrom-PropertiesEscapes([string] $text) {
    return [regex]::Replace($text, '\\(u[0-9A-Fa-f]{4}|.)', {
        param($m)
        $e = $m.Groups[1].Value
        switch -CaseSensitive ($e) {
            't' { return "`t" }
            'n' { return "`n" }
            'r' { return "`r" }
            'f' { return "`f" }
            default {
                if ($e.Length -eq 5) { return [string][char][Convert]::ToInt32($e.Substring(1), 16) }
                return $e
            }
        }
    })
}

# A value as java.util.Properties.store writes it.
function ConvertTo-PropertiesValue([string] $text) {
    $out = [Text.StringBuilder]::new()
    for ($i = 0; $i -lt $text.Length; $i++) {
        $c = $text[$i]
        switch -CaseSensitive ([string]$c) {
            '\' { [void]$out.Append('\\'); continue }
            "`t" { [void]$out.Append('\t'); continue }
            "`n" { [void]$out.Append('\n'); continue }
            "`r" { [void]$out.Append('\r'); continue }
            "`f" { [void]$out.Append('\f'); continue }
            default {
                if ($c -eq [char]' ' -and $i -eq 0) { [void]$out.Append('\ ') }
                elseif ($c -in [char]'=', [char]':', [char]'#', [char]'!') { [void]$out.Append('\').Append($c) }
                elseif ([int]$c -lt 0x20 -or [int]$c -gt 0x7E) { [void]$out.Append(('\u{0:X4}' -f [int]$c)) }
                else { [void]$out.Append($c) }
            }
        }
    }
    return $out.ToString()
}

# The saved settings: key 'proxy' (every app) or 'proxy.<package>' -> 'direct', 'windows',
# host:port or socks5://host:port. As with Properties, the last line wins, then ProxySetting.parse. None
# when the file is not in Properties form, as ProxySetting.load.
function Get-ProxySettings {
    $settings = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
    $raw = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
    $file = Read-ProxyProperties
    if ($file.Malformed) { return ,$settings }
    foreach ($entry in $file.Entries) {
        if ($entry.Key -ceq 'proxy' -or $entry.Key.StartsWith('proxy.', [StringComparison]::Ordinal)) { $raw[$entry.Key] = $entry.Value }
    }
    foreach ($key in $raw.Keys) {
        $value = ConvertTo-ProxyValue $raw[$key]
        if ($value) { $settings[$key] = $value }
    }
    return ,$settings
}

# Saves the proxy of every app ($pkg empty) or of one package, as ProxySetting.save does:
# 'windows' for every app removes the setting; $value $null removes a package's own setting
# (it uses every app's again). App processes started from now on use it.
function Set-ProxySetting([string] $pkg, [string] $value) {
    if ($script:PrivateDesktop) {
        if ([string]::IsNullOrEmpty($value)) { $value = 'windows' }
        $arguments = @('proxy')
        if ($pkg) { $arguments += $pkg }
        $arguments += $value
        $null = Invoke-PrivateDesktopCommand $arguments
        Sync-PrivateDesktopState; return
    }
    if ($pkg -and $pkg -cnotmatch '\A[A-Za-z0-9_.]+\z') { throw "Invalid package: $pkg" }
    if ($null -ne $value -and $value -ne '') {
        $value = ConvertTo-ProxyValue $value
        if (-not $value) { throw 'Invalid proxy setting' }
    } else { $value = $null }
    $key = if ($pkg) { "proxy.$pkg" } else { 'proxy' }
    if (-not $pkg -and $value -eq 'windows') { $value = $null }
    $file = Read-ProxyProperties
    # As ProxySetting.save: a file Properties.load cannot read is not replaced.
    if ($file.Malformed) { throw "${script:ProxyFile}: Malformed \uxxxx encoding." }
    $drop = [System.Collections.Generic.HashSet[int]]::new()
    foreach ($entry in $file.Entries) {
        if ($entry.Key -ceq $key) { for ($n = 0; $n -lt $entry.Count; $n++) { [void]$drop.Add($entry.First + $n) } }
    }
    $lines = [System.Collections.Generic.List[string]]::new()
    if (-not (Test-Path -LiteralPath $script:ProxyFile)) {
        $lines.Add('#Gesher''s proxy: gesher-app proxy [PACKAGE] host:port|socks5://host:port|direct|windows')
    }
    for ($n = 0; $n -lt $file.Lines.Count; $n++) { if (-not $drop.Contains($n)) { $lines.Add($file.Lines[$n]) } }
    if ($value) {
        # A last line ending in an odd number of backslashes would continue into the new one.
        if ($lines.Count -gt 0 -and ([regex]::Match($lines[$lines.Count - 1], '\\*\z').Length % 2) -eq 1) { $lines.Add('') }
        $lines.Add($key + '=' + (ConvertTo-PropertiesValue $value))
    }
    $directory = Split-Path -Parent $script:ProxyFile
    if (-not (Test-Path -LiteralPath $directory)) { [void](New-Item -ItemType Directory -Path $directory) }
    [IO.File]::WriteAllLines($script:ProxyFile, $lines, [Text.Encoding]::GetEncoding(28591))
}

# A saved setting as the panel shows it.
function Get-ProxyDisplayText([string] $value) {
    switch ($value) {
        'direct' { return Get-GesherText 'cp_proxy_mode_direct' }
        'windows' { return Get-GesherText 'cp_proxy_mode_windows' }
        default { return $value }
    }
}

# Fills a mode ComboBox and its address TextBox for a saved value ($null: the package
# uses every app's setting, with -WithInherit; every app's Windows' settings otherwise).
function Initialize-ProxyEditor($combo, $address, [string] $value, [switch] $WithInherit) {
    $combo.Items.Clear()
    $modes = [System.Collections.Generic.List[object]]::new()
    if ($WithInherit) { $modes.Add(@('inherit', (Get-GesherText 'cp_proxy_mode_inherit'))) }
    $modes.Add(@('windows', (Get-GesherText 'cp_proxy_mode_windows')))
    $modes.Add(@('direct', (Get-GesherText 'cp_proxy_mode_direct')))
    $modes.Add(@('server', (Get-GesherText 'cp_proxy_mode_server')))
    foreach ($mode in $modes) {
        $item = [System.Windows.Controls.ComboBoxItem]::new()
        $item.Tag = $mode[0]
        $item.Content = $mode[1]
        [void]$combo.Items.Add($item)
    }
    $selected = if (-not $value) { if ($WithInherit) { 'inherit' } else { 'windows' } }
        elseif ($value -eq 'direct' -or $value -eq 'windows') { $value } else { 'server' }
    $address.Text = if ($selected -eq 'server') { $value } else { '' }
    foreach ($item in $combo.Items) { if ($item.Tag -eq $selected) { $combo.SelectedItem = $item } }
    $address.IsEnabled = ($selected -eq 'server')
    $combo.Add_SelectionChanged({
        param($sender, $e)
        $isServer = ($sender.SelectedItem -and $sender.SelectedItem.Tag -eq 'server')
        $address.IsEnabled = $isServer
        if ($isServer) { [void]$address.Focus() }
    }.GetNewClosure())
}

# The editor's setting: @{ Valid; Value } (Value $null = every app's setting for a package).
function Read-ProxyEditor($combo, $address) {
    $mode = if ($combo.SelectedItem) { [string]$combo.SelectedItem.Tag } else { 'windows' }
    switch ($mode) {
        'inherit' { return @{ Valid = $true; Value = $null } }
        'server' {
            $value = ConvertTo-ProxyValue $address.Text
            if (-not $value -or $value -eq 'direct' -or $value -eq 'windows') {
                return @{ Valid = $false; Value = $null; Text = [string]$address.Text }
            }
            return @{ Valid = $true; Value = $value }
        }
        default { return @{ Valid = $true; Value = $mode } }
    }
}

# The proxy of every app ($pkg empty) or of one app (proxy.<package>, over every app's
# setting); app processes started from now on use it. True when it was saved.
function Show-ProxyDialog([string] $pkg = '', [string] $label = $pkg) {
    [xml]$dialogXaml = @"
<Window xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
        xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
        Width="500" SizeToContent="Height"
        WindowStartupLocation="CenterOwner"
        ResizeMode="NoResize"
        ShowInTaskbar="False"
        WindowStyle="None"
        AllowsTransparency="True"
        FlowDirection="$flowDirection"
        FontFamily="Segoe UI Variable, Segoe UI, Tahoma, Arial"
        Background="Transparent">
    <Window.Resources>
        <Style TargetType="Button">
            <Setter Property="Padding" Value="18,10"/>
            <Setter Property="FontSize" Value="13"/>
            <Setter Property="FontWeight" Value="SemiBold"/>
            <Setter Property="Cursor" Value="Hand"/>
            <Setter Property="MinHeight" Value="40"/>
            <Setter Property="FocusVisualStyle" Value="{x:Null}"/>
            <Setter Property="BorderThickness" Value="1"/>
            <Setter Property="BorderBrush" Value="#C4C6D0"/>
            <Setter Property="Background" Value="#EEF1F8"/>
            <Setter Property="Foreground" Value="#415F91"/>
            <Setter Property="Template">
                <Setter.Value>
                    <ControlTemplate TargetType="Button">
                        <Border Background="{TemplateBinding Background}"
                                BorderBrush="{TemplateBinding BorderBrush}"
                                BorderThickness="{TemplateBinding BorderThickness}"
                                CornerRadius="22"
                                Padding="{TemplateBinding Padding}">
                            <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center" RecognizesAccessKey="True"/>
                        </Border>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
    </Window.Resources>
    <Border Padding="30" Background="#F7F8FF" CornerRadius="30" Margin="14"
            BorderBrush="#E4E7F0" BorderThickness="1">
        <Border.Effect>
            <DropShadowEffect Color="#273246" BlurRadius="26" ShadowDepth="7" Opacity="0.24"/>
        </Border.Effect>
        <StackPanel>
            <TextBlock Name="DialogHeading" FontSize="22" FontWeight="SemiBold" Foreground="#191C20" TextWrapping="Wrap"/>
            <TextBlock Name="DialogPackage" FontSize="12" Foreground="#74777F" Margin="0,2,0,0"/>
            <TextBlock Name="DialogDetail" FontSize="12" Foreground="#44474E" TextWrapping="Wrap" Margin="0,10,0,14"/>
            <StackPanel Orientation="Horizontal">
                <ComboBox Name="DialogProxyMode" Width="200" Padding="10,9" Background="#EEF1F8" BorderBrush="#C4C6D0" VerticalContentAlignment="Center" Margin="0,0,8,0"/>
                <TextBox Name="DialogProxyAddress" Width="185" Padding="10,9" Background="#EEF1F8" BorderBrush="#C4C6D0" VerticalContentAlignment="Center" FlowDirection="LeftToRight"/>
            </StackPanel>
            <TextBlock Name="DialogError" FontSize="12" Foreground="#BA1A1A" TextWrapping="Wrap" Margin="0,8,0,0" Visibility="Collapsed"/>
            <StackPanel Orientation="Horizontal" HorizontalAlignment="Right" Margin="0,20,0,0">
                <Button Name="BtnCancel" IsCancel="True" MinWidth="85" Margin="0,0,8,0"/>
                <Button Name="BtnSave" IsDefault="True" MinWidth="85" Background="#415F91" BorderBrush="#415F91" Foreground="#FFFFFF"/>
            </StackPanel>
        </StackPanel>
    </Border>
</Window>
"@
    $dialog = [System.Windows.Markup.XamlReader]::Load([System.Xml.XmlNodeReader]::new($dialogXaml))
    $heading = if ($pkg) { Get-GesherText 'cp_proxy_app_title' @($label) } else { Get-GesherText 'cp_btn_proxy_all' }
    $dialog.Title = $heading
    $dialog.FindName('DialogHeading').Text = $heading
    $packageText = $dialog.FindName('DialogPackage')
    if ($pkg -and $label -ne $pkg) { $packageText.Text = $pkg } else { $packageText.Visibility = [System.Windows.Visibility]::Collapsed }
    $dialog.FindName('DialogDetail').Text = if ($pkg) { Get-GesherText 'cp_proxy_app_desc' } else { Get-GesherText 'cp_proxy_desc' }
    $dialog.FindName('BtnCancel').Content = Get-GesherText 'cp_update_cancel'
    $dialog.FindName('BtnSave').Content = Get-GesherText 'cp_proxy_save'
    $mode = $dialog.FindName('DialogProxyMode')
    $address = $dialog.FindName('DialogProxyAddress')
    $address.ToolTip = Get-GesherText 'cp_proxy_address_hint'
    $current = $null
    [void](Get-ProxySettings).TryGetValue($(if ($pkg) { "proxy.$pkg" } else { 'proxy' }), [ref] $current)
    Initialize-ProxyEditor $mode $address $current -WithInherit:([bool]$pkg)
    $dialog.Owner = $window
    if ($window.Icon) { $dialog.Icon = $window.Icon }
    $state = @{ Saved = $false }
    $dialog.FindName('BtnSave').Add_Click({
        $choice = Read-ProxyEditor $mode $address
        $errorText = $dialog.FindName('DialogError')
        if (-not $choice.Valid) {
            $errorText.Text = Get-GesherText 'cp_proxy_invalid' @($choice.Text)
            $errorText.Visibility = [System.Windows.Visibility]::Visible
            [void]$address.Focus()
            return
        }
        try {
            Set-ProxySetting $pkg $choice.Value
            $state.Saved = $true
            $dialog.Close()
        } catch {
            $errorText.Text = Get-GesherText 'cp_proxy_save_failed' @($_.Exception.Message)
            $errorText.Visibility = [System.Windows.Visibility]::Visible
        }
    })
    $dialog.ShowDialog() | Out-Null
    return $state.Saved
}
