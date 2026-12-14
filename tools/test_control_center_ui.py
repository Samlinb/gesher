#!/usr/bin/env python3
"""Static checks of the Control Center's WPF resources and texts.

Runs without Windows. Every window view is composed the way the view loader
composes it (the shared theme, then each page include in place); within that
whole document every StaticResource/DynamicResource key must be defined by the
theme or the view, or be one the controller supplies at load time. Every text
key the views and the panel scripts use must exist in English and Hebrew in the
source catalog tools/i18n/messages.json (ui-messages.json is generated from
it), and Setup (gesher.iss) must install every view, page and dot-sourced
panel script.
WPF loading itself is exercised on Windows by the Android*Checks and
ControlPanel*Checks scripts.

    python3 tools/test_control_center_ui.py [--root DIR]
"""
import argparse
import json
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

WPF = '{http://schemas.microsoft.com/winfx/2006/xaml/presentation}'
XAML = '{http://schemas.microsoft.com/winfx/2006/xaml}'
INCLUDE = '{urn:gesher:panel-view}Include'
THEME_FILE = 'gesher-panel-theme.xaml'
REFERENCE = re.compile(r'\{(StaticResource|DynamicResource) ([A-Za-z0-9_.]+)\}')
TEXT_RESOURCE = re.compile(r'\{DynamicResource Text_([A-Za-z0-9_]+)\}')
# Text keys named as string literals in the panel scripts: Get-GesherText
# arguments, route labels, status keys and lookup tables.
TEXT_LITERAL = re.compile(r"""['"]((?:cp|android)_[a-z0-9_]+)['"]""")
PANEL_SCRIPTS = ('gesher-control-panel.ps1', 'gesher-android-*.ps1', 'gesher-panel-*.ps1')
DOT_SOURCE = re.compile(r"""^\s*\.\s*\(Join-Path \$(?:here|PSScriptRoot) '([^']+)'\)""", re.M)


class Checks:
    def __init__(self):
        self.failures = []
        self.count = 0

    def expect(self, condition, message):
        self.count += 1
        if not condition:
            self.failures.append(message)


def keys_of(root):
    return {element.get(XAML + 'Key') for element in root.iter() if element.get(XAML + 'Key')}


def runtime_resources(scripts):
    """Keys the controller supplies: New-PanelView 'view' @{ Key = ... } or $view.Resources['Key'] = ..."""
    keys = set()
    for source in scripts.values():
        for table in re.findall(r"New-PanelView\s+'[a-z]+'\s+@\{(.*?)\}\s*$", source, re.M):
            keys.update(re.findall(r'([A-Za-z]+)\s*=', table))
        keys.update(re.findall(r"\.Resources\['([A-Za-z]+)'\]\s*=", source))
    return keys


def compose(package, path, checks):
    """The view as the loader builds it: page includes replaced by their pages."""
    root = ET.parse(path).getroot()
    pending = [root]
    while pending:
        parent = pending.pop()
        for index, child in enumerate(list(parent)):
            if child.tag == INCLUDE:
                page_file = package / f"gesher-panel-page-{child.get('Page')}.xaml"
                checks.expect(page_file.is_file(), f'{path.name}: include of missing {page_file.name}')
                if page_file.is_file():
                    page = ET.parse(page_file).getroot()
                    parent.remove(child)
                    parent.insert(index, page)
                    pending.append(page)
            else:
                pending.append(child)
    return root


def check_views(package, scripts, checks):
    theme_path = package / THEME_FILE
    theme_keys = keys_of(ET.parse(theme_path).getroot()) if theme_path.is_file() else set()
    supplied = runtime_resources(scripts)
    texts = set()
    views = [p for p in sorted(package.glob('gesher-panel-*.xaml'))
             if p.name != THEME_FILE and not p.name.startswith('gesher-panel-page-')]
    checks.expect(len(views) >= 4, f'expected the dashboard, confirm, message and appinfo views, found {len(views)}')
    for path in views:
        root = compose(package, path, checks)
        checks.expect(root.tag == WPF + 'Window', f'{path.name}: the root element is not a Window')
        own = keys_of(root)
        for element in root.iter():
            for value in element.attrib.values():
                for kind, key in REFERENCE.findall(value):
                    if key.startswith('Text_'):
                        texts.add(key[len('Text_'):])
                        continue
                    defined = key in own or key in theme_keys or (kind == 'DynamicResource' and key in supplied)
                    checks.expect(defined, f'{path.name}: {kind} {key} is not defined by the theme or the view')
    for path in [theme_path] + sorted(package.glob('gesher-panel-page-*.xaml')):
        if path.is_file():
            texts.update(TEXT_RESOURCE.findall(path.read_text(encoding='utf-8')))
    return texts


def check_texts(catalog_path, scripts, texts, checks):
    catalog = json.loads(catalog_path.read_text(encoding='utf-8'))['messages']
    used = {key: 'XAML' for key in texts}
    for name, source in scripts.items():
        for key in TEXT_LITERAL.findall(source):
            used.setdefault(key, name)
    for key, user in sorted(used.items()):
        entry = catalog.get(key)
        checks.expect(entry is not None, f'{key} ({user}): missing from tools/i18n/messages.json')
        if entry is not None:
            for language in ('en', 'he'):
                checks.expect(bool(entry.get(language)), f'{key} ({user}): no {language} text')
    return len(used)


def check_setup(package, scripts, checks):
    """Setup installs each Control Center file next to gesher-control-panel.ps1."""
    setup = (package / 'gesher.iss').read_text(encoding='utf-8-sig')
    required = {path.name for path in package.glob('gesher-panel-*.xaml')}
    for source in scripts.values():
        required.update(DOT_SOURCE.findall(source))
    for name in sorted(required):
        entry = f'Source: "{name}"; DestDir: "{{app}}"; Flags: ignoreversion'
        checks.expect(entry in setup, f'gesher.iss does not install {name}')


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    package = args.root / 'tools/package'
    scripts = {}
    for pattern in PANEL_SCRIPTS:
        for path in sorted(package.glob(pattern)):
            scripts[path.name] = path.read_text(encoding='utf-8-sig')
    checks = Checks()
    texts = check_views(package, scripts, checks)
    used = check_texts(args.root / 'tools/i18n/messages.json', scripts, texts, checks)
    check_setup(package, scripts, checks)
    for message in checks.failures:
        print('FAIL:', message)
    if checks.failures:
        return 1
    print(f'PASS: Control Center UI resources and texts ({checks.count} checks, {used} text keys)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
