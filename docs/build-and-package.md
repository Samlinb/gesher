# Build and package from a defined source

Use this guide with [the native build recipe](../README.md#building),
[framework build](framework-build.md), [boot image](boot-image.md),
[installer behavior](installer.md) and [desktop responsibilities](architecture.md#desktop-script-responsibilities).

## Choose and record the source

Record `git rev-parse HEAD` and `git status --short` before building. Retain the
checkout SHA, workflow run ID and attempt, supplier receipts, assembly ledger,
installer version, checksum and test outcome together. For a PR, GitHub's merge
checkout and API head SHA can differ: `tools/ci/source_identity.py` handles that
distinction. Do not replace either with a guessed branch head.

The authoritative complete build is `.github/workflows/ci.yml`: a main push,
PR run, or manual `workflow_dispatch` on a selected ref. Release tag pushes use
that same pipeline. Running a workflow or publishing is a separate action from
preparing local changes. A dirty local checkout has no corresponding qualified
CI artifact until its changes have gone through that pipeline.

## Existing installer pipeline

The `package` job consumes the committed `tools/ci/package_artifacts.json`:

| Artifact | Producer | Assembly owner |
| --- | --- | --- |
| windows-x64 | build | windows_x64 |
| framework | framework / framework | framework |
| graphics | graphics / build | graphics |
| angle | angle / probe-build | angle |
| arm64 | arm64 / build | arm64 |
| boot-image | boot-image / compile | boot_image |
| media | media / media | media |

In that job, the existing sequence is:

1. Run desktop script checks on Windows.
2. Run `python tools/ci/artifact_receipt.py --batch tools/ci/package_artifacts.json --destination ci-suppliers/package`.
   The destination must be new. This verifies the committed manifest, checkout,
   repository, run/attempt and successful producer identity. It stages the batch,
   revalidates live supplier identity, then publishes the artifacts together.
   This command requires the real Actions context and GitHub API access/token;
   it is not an offline downloader for arbitrary artifacts.
3. For each owner in the table's order, run
   `python tools/surface/assemble-artifacts.py --source ci-suppliers/package/artifacts/OWNER --destination dist --ledger ci-owners.json --owner OWNER`.
   Preserve the order and ownership ledger; do not overlay unrelated files.
4. Run `python tools/web3/host_roles.py verify --dist dist` to reject test-only
   query fixtures in production inputs.
5. Compute the version with `python tools/ci/release_version.py`. Use Inno Setup
   6.5 or newer in the 6.x series (including its Hebrew language file). CI pins
   the publisher's Inno Setup 6.7.4 installer by SHA-256 through
   `tools/ci/prepare_inno_setup.ps1`; it does not infer the compiler engine version
   from the `ISCC.exe` frontend's file metadata. First compile
   `tools/package/gesher-usb-broker.iss` with `/DSharedRuntimePayload`, the same
   `/DBuildDir` and `/DAppVersion`, and the verified `/DFilesystemToolsDir`.
   Copy that result to `dist/protected-runtime-setup.exe`, then compile the main installer:
   `ISCC.exe /Qp /DBuildDir=ABSOLUTE_DIST /DAppVersion=VERSION /OABSOLUTE_INSTALLER tools/package/gesher.iss`.
   Generate `SHA256SUMS.txt` for the resulting executable.
6. Test that installer in the disposable CI Windows environment: install, verify
   installed metadata/helpers, run actual applications with
   `GESHER_REQUIRE_BOOT_IMAGE=1`, check upgrade/data retention and uninstall.
   Consult the workflow for the complete current checks. Do not run these steps
   against a developer's active installation.

The `gesher-setup` artifact is uploaded before installation tests. Its presence
alone therefore does **not** mean the package job passed. Check the job and e2e
outcomes. `publish-release.yml` separately verifies and publishes the exact
tested installer; do not rebuild a different executable for release.

### Shared protected-runtime payload

The main installer and portable ZIP contain the ordinary App files once. Their
`protected-runtime-setup.exe` reuses those adjacent files with Inno's `external`
and compile-time `Hash` parameters. The authority binary and the filesystem
tools, corresponding sources, licenses and receipts stay embedded because they
are not part of the ordinary App tree. The separate authority installer built
without `/DSharedRuntimePayload` remains self-contained.

For a normal installation or update, Setup extracts its candidate App tree into
its temporary directory before invoking the protected installer with elevation.
This uses the candidate's files even when an older version is already installed.
The elevated installer verifies SHA-256 while copying each shared file, then
retains its existing checks over the protected destination, installed digests
and service lifecycle. The helper must remain beside its matching App files;
copying only its EXE elsewhere is not a standalone installation.

This reduces download duplication while requiring temporary disk space for the
extracted App tree during normal Setup. Inno deletes that tree when Setup exits,
including failed or cancelled installations. Portable extraction still leaves
the machine-runtime prerequisite unchanged. CI compiles and checks both modes,
reports their actual sizes, and exercises normal installation, reinstall and
portable operation through the existing Windows gates.
The compiler regression suite also runs in the early Windows host-contract jobs
on both Windows images, so compiler/bootstrap failures are reported before the
long runtime supplier builds finish.

## Requirements and limits of local rebuilding

Native production compilation requires Linux/WSL and the pinned llvm-mingw
archive/selected pthread overlay described in the README. Framework, graphics,
ANGLE, ARM64, media and boot-image have their own producer recipes in the
workflows; a native-only build is not a complete installer. Windows packaging
requires Inno Setup 6 and Windows/ART integration checks. Dependency sources,
patches and toolchain selections come from the checked-out recipes, not the
contents of an installed Gesher directory.

Without the complete source-bound supplier batch and Actions receipts, local
ISCC output is only an unqualified development package. A version string or
checksum does not establish coherent provenance or compatibility. Do not fill
missing suppliers from an active installation, compile-only artifacts from
another source, or individually rebuilt files. Stop and report the missing
producer or evidence instead. This guide establishes traceable inputs; it does
not claim bit-for-bit reproducibility of all tool outputs.

## Derived outputs

`out*` build trees, `dist`, `ci-suppliers`, `ci-owners.json`, `installer` and
local `outputs/` contain derived material, not new source. Keep installers and
receipts as validation artifacts outside the PR diff. The installed
`gesher-version.ini` is generated by Setup; editing it cannot qualify a build.
The Android profile and user application data are runtime state, never suppliers.
Local coordination notes also stay outside the PR.

## Validate script organization safely

From the repository root, use Windows PowerShell 5.1:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tests/windows/shell/ControlPanelActionChecks.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tests/windows/shell/InstallErrorChecks.ps1
```

These existing tests exercise production worker/native process code and error
propagation with isolated helper fixtures. They cover sequencing, busy/close
policy, Unicode/literal arguments, native stderr, failure paths and handle
cleanup. They do not prove actual Android install, camera, permissions, boot
or application behavior. Full package/e2e jobs supply the Windows/ART evidence.
After extraction, keep the tests pointed at the production module and include
that module explicitly in `gesher.iss`; the package job checks its installed
presence. No active installation needs modification for these local checks.

## Organization change validation (2026-11-23)

Base: `bcfb5044029d486e17138dc417f3ced81524cf3f`; local uncommitted organization
changes. Windows PowerShell 5.1 passed `ControlPanelActionChecks.ps1` (219),
`InstallErrorChecks.ps1` (62), and `ControlPanelIdleChecks.ps1` (10 counter and
22 WPF lifecycle checks). The failed-start native census closed all 64 owned
handles across 32 attempts; deliberate negative controls detected omitted closes.
All package PowerShell scripts parsed, and direct dot-sourcing loaded both action
functions. A source comparison confirmed the extracted implementation and the
remaining panel were unchanged apart from loading the new module. `git diff
--check` passed. The installer manifest includes the new script and CI checks
its installed presence; that installed check has not run locally.

No full native/framework rebuild, installer compilation, install/upgrade, or
Windows/ART application run was performed for this change. Those are pending CI
validation, requiring the complete source-bound supplier batch and disposable
Windows environment described above. No diagnosis of any previous local
installer failure is implied by this refactor.

## Presentation resources

Ship `gesher-panel-view.ps1` and all three `gesher-panel-*.xaml` files beside the
panel, using the explicit Inno manifest entries. The loader uses its script
location, not the working directory. CI verifies installed presence. Run
`powershell -NoProfile -STA -ExecutionPolicy Bypass -File tests/windows/shell/ControlPanelPresentationChecks.ps1`
to load the production resources without showing the dashboard or starting its
runtime/profile operations. This checks WPF loading, translation resources,
confirmation style selection and package PowerShell syntax; it is not an
installer or Windows/ART integration test.

For frame presentation, build `window_frame_test` and run its executable on
Windows (the native Windows contract track does this with a 30-second bound).
It uses a private desktop and the production header without starting Android.
A standalone local compile uses C++17, Windows 10 API definitions, `-UNOGDI
-Wall -Wextra -Werror`, and user32/gdi32. Separately compile the production
`gesher_window.cc` translation unit with the POSIX and Windows include paths;
the standalone fixture alone cannot establish full Window integration.
`ControlPanelPresentationChecks.ps1 -PackageDirectory PATH` also accepts an
isolated package-layout copy of the helper/XAML/catalog files for relocation
checks without installing anything.
