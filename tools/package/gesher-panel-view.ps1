# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Presentation only. Call on the WPF dispatcher; caller owns events and lifetime.
# Every view merges gesher-panel-theme.xaml before it is parsed, so the view's
# StaticResource references reach the theme's styles. A view names its screens
# with <page:Include Page="name"/>; each is replaced, before parsing, by
# gesher-panel-page-<name>.xaml, so the window keeps one tree and one name scope.

function Read-PanelXaml([string] $FileName) {
    return [IO.File]::ReadAllText((Join-Path $PSScriptRoot $FileName), [Text.Encoding]::UTF8)
}

# The view's XAML document with the theme inside its placeholder:
# <Window.Resources><ResourceDictionary><ResourceDictionary.MergedDictionaries/>.
function Get-PanelViewDocument([string] $Name) {
    [xml]$document = Read-PanelXaml ('gesher-panel-{0}.xaml' -f $Name)
    [xml]$theme = Read-PanelXaml 'gesher-panel-theme.xaml'
    $namespaces = [System.Xml.XmlNamespaceManager]::new($document.NameTable)
    $namespaces.AddNamespace('wpf', 'http://schemas.microsoft.com/winfx/2006/xaml/presentation')
    $placeholder = $document.SelectSingleNode(
        '/wpf:Window/wpf:Window.Resources/wpf:ResourceDictionary/wpf:ResourceDictionary.MergedDictionaries', $namespaces)
    if ($null -eq $placeholder) { throw "gesher-panel-$Name.xaml has no theme placeholder" }
    [void]$placeholder.AppendChild($document.ImportNode($theme.DocumentElement, $true))
    Expand-PanelPageIncludes $document
    return $document
}

function Expand-PanelPageIncludes([xml] $Document) {
    $namespaces = [System.Xml.XmlNamespaceManager]::new($Document.NameTable)
    $namespaces.AddNamespace('page', 'urn:gesher:panel-view')
    foreach ($include in @($Document.SelectNodes('//page:Include', $namespaces))) {
        $name = $include.GetAttribute('Page')
        if ($name -notmatch '\A[a-z]+\z') { throw "Invalid Control Center page name: $name" }
        [xml]$page = Read-PanelXaml ('gesher-panel-page-{0}.xaml' -f $name)
        [void]$include.ParentNode.ReplaceChild($Document.ImportNode($page.DocumentElement, $true), $include)
    }
}

function New-PanelView([ValidateSet('dashboard', 'confirm', 'message', 'appinfo')] [string] $Name, [hashtable] $Resources) {
    $document = Get-PanelViewDocument $Name
    $reader = [System.Xml.XmlNodeReader]::new($document)
    try { $view = [System.Windows.Markup.XamlReader]::Load($reader) }
    finally { $reader.Close() }
    # Object resources reach template instances too, without parsing translated
    # braces, ampersands, tabs or Hebrew as XML or markup extensions.
    $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($match in [regex]::Matches($document.OuterXml, '\{DynamicResource Text_([A-Za-z0-9_]+)\}')) {
        $key = $match.Groups[1].Value
        if ($seen.Add($key)) {
            $view.Resources["Text_$key"] = [string](Get-GesherText $key)
        }
    }
    foreach ($key in $Resources.Keys) { $view.Resources[$key] = $Resources[$key] }
    return $view
}
