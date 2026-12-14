# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Dot-source after creating the dashboard $window: defines the production
# Settings navigation (Show-AndroidScreen and the routes it uses) over that
# window's controls, so a check can open a Control Center page the way the
# panel does. Host sensors and the launcher clock are not read.
param(
    [Parameter(Mandatory)] $Window,
    [Parameter(Mandatory)] [string] $PanelSource
)

$navigationTokens = $null; $navigationErrors = $null
$navigationAst = [Management.Automation.Language.Parser]::ParseInput($PanelSource, [ref]$navigationTokens, [ref]$navigationErrors)
if ($navigationErrors.Count) { throw ($navigationErrors | Out-String) }
foreach ($navigationFunction in 'Update-AndroidHomeApps', 'Set-AndroidCategory', 'Show-AndroidScreen', 'Go-AndroidBack') {
    $navigationDefinition = @($navigationAst.FindAll({ param($node)
        $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq $navigationFunction
    }, $true))
    if ($navigationDefinition.Count -ne 1) { throw "Expected one production function: $navigationFunction" }
    . ([scriptblock]::Create($navigationDefinition[0].Extent.Text))
}
$navigationRoutes = @($navigationAst.FindAll({ param($node)
    $node -is [Management.Automation.Language.AssignmentStatementAst] -and $node.Left.Extent.Text -eq '$script:AndroidRoutes'
}, $true))
if ($navigationRoutes.Count -ne 1) { throw 'Expected one production Settings route table' }
. ([scriptblock]::Create($navigationRoutes[0].Extent.Text))

function Update-AndroidHostIndicators([switch] $Force) { }
function Update-AndroidClock { }
function Update-PcStorageView { }

$homeApps = $Window.FindName('AndroidHomeApps')
$homeEmpty = $Window.FindName('AndroidNoApps')
$homeSearch = $Window.FindName('AndroidHomeSearch')
$homeSearchHint = $Window.FindName('AndroidHomeSearchHint')
$androidAppsCount = $Window.FindName('AndroidAppsCount')
$homePage = $Window.FindName('AndroidHomePage')
$settingsPage = $Window.FindName('AndroidSettingsPage')
$categoryList = $Window.FindName('AndroidSettingsCategories')
$detailHost = $Window.FindName('AndroidSettingsDetail')
$appsOverview = $Window.FindName('AndroidAppsOverview')
$pageTitle = $Window.FindName('AndroidSettingsPageTitle')
$panelScroll = $Window.FindName('PanelScroll')
$panelLayout = $Window.FindName('PanelLayout')
$appsSplitter = $Window.FindName('AppsSplitter')
$upperCardsRow = $Window.FindName('UpperCardsRow')
$upperCardsScroll = $Window.FindName('UpperCardsScroll')
$script:InlineAppInfoState = $null
$script:AndroidPage = 'home'
$script:AndroidPageBeforeRecents = 'home'
