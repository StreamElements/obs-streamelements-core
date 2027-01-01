# Build

## The plug-in does not build standalone

It must sit at `obs-studio/plugins/obs-streamelements-core`, with the sibling
`obs-studio/plugins/obs-browser` present — `SEBrowserWidget.cpp` includes
`../../obs-browser/panel/browser-panel.hpp` by relative path. **Configure and
build from the obs-studio root**, not from this directory.

On Windows the preset is `windows-x64-streamelements`, defined in
`CMakeUserPresets.json` here (CI copies it to the obs-studio root and deletes
it from here).

## Registering the plug-in in an OBS tree is version-dependent

This is the single most common build failure, and it is in the *host* tree, not
in this repository.

At the pinned tag — 32.2.2 — the macro is **`add_obs_plugin`**, and that is
what both CI jobs write. The spelling tracks the pin, so it changes if the pin
does.

**OBS 33.0.0 renamed `add_obs_plugin` to `add_core_module`**, and replaced the
removed `obs_add_core_module()` runtime call with a list baked at configure
time by `set_obs_core_modules()`, which generates `libobs/obs-core-modules.c`
— and libobs links it.

So on a 33.x tree anything that **replaces** `plugins/CMakeLists.txt` — as
the Windows CI job does, to build only libobs and this plug-in — must write
**both** lines, or libobs fails on a missing source file, with an error that
has nothing to do with this plug-in. Appending to upstream's file instead (what
the macOS job does) needs only the rename. `set_obs_core_modules()` also
appears twice in upstream's file; the other is the early return under
`if(NOT ENABLE_CORE_MODULES)`, so an insertion has to target the last one.

## The pin is a compatibility floor, not "the version that ships"

libobs rejects a module whose baked `LIBOBS_API_VER` is greater than its own.
`OBS_DECLARE_MODULE()` in `obs-streamelements-core-plugin.cpp` exports
`obs_module_ver()` returning `LIBOBS_API_VER` as it stood in the headers the
DLL compiled against, and `obs_open_module` compares it:

```c
/* Reject plugins compiled with a newer libobs. Patch version (lower 16-bit) is ignored. */
uint32_t ver = mod.ver ? mod.ver() & 0xFFFF0000 : 0;
if (ver > LIBOBS_API_VER) {
        blog(LOG_WARNING, "Module '%s' compiled with newer libobs %d.%d", ...);
        return MODULE_INCOMPATIBLE_VER;
}
```

That returns before `load_state = OBS_MODULE_ENABLED`, so **none** of the
plug-in runs: no crash, no dialog, no line in our own log, and the module is
simply absent from the host log's `Loaded Modules` list. The only trace is that
one `LOG_WARNING` from libobs, and scenes referencing our source types then log
`Source ID '...' not found`.

The comparison is one-directional — a module built against an older libobs
loads on a newer host without complaint — so the pin has to be the **oldest**
OBS we support, never the newest. `26.11.10.1096` was built against 33.0.1 and
was therefore inert on every OBS 32.x install.

OBS 31.1.0 on Windows ships Qt 6.8.3. Build against that host's Qt SDK:
a plug-in importing `qt_version_tag_6_11` cannot load on Qt 6.8.
OBS 33.1 also checks SE.Live's module metadata before initialization.
CMake derives `manifest.json` from `Version.generated.hpp` and packages it
with the Windows module data and in the macOS bundle's Resources directory.

Two consequences worth keeping together:

- The patch byte is masked, so a 32.2.2 build still loads on 32.2.0 and
  32.2.1. `OBS_REQUIRE_VERSION` in `CI/obs-streamelements-installer/common.nsh`
  may sit below the pin inside one `major.minor`, and must be raised with it
  across one.
- `OBS_DOWNLOAD_VERSION` in that same file is the OBS the installer fetches
  when none is present, so it must never be older than `CHECKOUT` — otherwise
  a fresh install provisions a host that cannot load the payload the installer
  is about to write.

Those two rules, the equality of the two `CHECKOUT` values and the one that
closes the loop — a requirement no newer than what the installer downloads, or
it fetches an OBS it then refuses — were prose in three files and nothing
checked them, which is how `1096` shipped.
`check_the_obs_version_pins_stay_consistent` parses all three constants and
asserts all four (CORE-4673); see [Enforced invariants](invariants.md).

The only obs-provided helpers this repository's `CMakeLists.txt` calls are
`set_target_properties_obs` and `find_qt`; both exist at 32.2.1 and 33.0.1.

## Windows install layouts

The CI zip is an input to NSIS, not an installed plug-in tree. It retains
the existing `obs-plugins/64bit` and `data/obs-plugins` staging paths.
Standard setup selects the layout by OBS version. Portable setup retains both
layouts, keeping the module name unchanged.

| Target | OBS 33+ | OBS 31.1 through 32.x |
| --- | --- | --- |
| Standard | `%ProgramData%\obs-studio\plugins\obs-streamelements-core\` | `<OBS root>\obs-plugins\64bit\` |
| Portable | `<OBS root>\plugins\obs-streamelements-core\` | `<OBS root>\obs-plugins\64bit\` |

Standard OBS 33 uses `data\` inside the plug-in directory. Legacy installs use
`<OBS root>\data\obs-plugins\obs-streamelements-core\`. The standard upgrade
retires the competing SE.Live layout after publication; otherwise OBS 32 can
see both copies at the same time.

When migrating to the modern layout, setup may retire a user-writable
legacy `obs-streamelements-core.dll`. It renames the pinned file by handle,
without using its contents for the new installation. The parent-directory
and redirection checks still apply. Modern setup leaves the old data tree
untouched and installs fresh packaged data in ProgramData. The old data
directory alone is not a discoverable plug-in. Migration retires only the
known SE.Live module DLL names, including historical Qt DLL aliases. It
does not open legacy symbols, helper programs, crash-handler DLLs, `.dymod`
files, or backups. Those files cannot initialize a second SE.Live module.
OBS 33 scans the new location before the legacy locations and skips a legacy
module with the same name once the new one has loaded. See
[Module lifecycle](module-lifecycle.md) for the extra process guard.

The updater takes `/D=` from the running `obs64.exe`, never from the
plug-in DLL. It passes `/PORTABLE` ahead of `/D=` when OBS started with a
portable flag or marker. For a manually selected portable ZIP without a
marker, pass `/PORTABLE` with `/D=<OBS root>` to setup. The uninstaller removes
both layouts without touching OBS user data. The standard package is shared
across standard OBS installs; each portable OBS root is independent.
macOS packaging is unchanged.

The updater applies the normal `allow_downgrade` setting on Windows, without
requiring `windows_dual_plugin_layout` in the target manifest. New manifests
still advertise that flag for older updaters that check it. A legacy-only
installer cannot remove the newer managed copies, so use a dual-layout
package for channel rollback.

Windows setup records its lock check, directory checks, payload staging and
publication, and any rollback in the Details pane and a local
`%ProgramData%\SE.Live-Setup-{GUID}\install.log`. A failure names the first
failed operation and includes the Windows error when the operation exposes
one. Directory policy rejections are separate from locks. The installer
creates a new protected log folder for each run and does not upload the log.
`makensis /DSE_DIAGNOSTIC_BUILD main.nsi` labels a build for support testing;
it does not change the payload or install rules.

For standard installation the helper also writes an untruncated `payload.log`
beside `install.log`. It records UTC timestamps, layout and paths, publication
and cleanup operations, Windows error codes and descriptions, and the SID and
rights behind a rejected permission entry. A failed sidecar write cannot
change the installation outcome. These local logs are not sent as analytics.

The `SELiveInstallerPayload` helper handles standard installs and removal.
Build it from `CI/installer-payload` and put the executable in both NSIS
`resources` folders before compiling either script. OBS 31.1 through 32.x use the
selected OBS tree's legacy location; OBS 33 uses the flat ProgramData layout.
The helper pins directory handles, opens children without following reparses,
and creates private staging entries without reusing somebody else's. It checks
SE.Live's existing payload and the ability to delete its entry via its parent;
it does not require the shared OBS directories to have an administrator owner
or prohibit creating siblings. It publishes and rolls back by handle, without
handing the checked names back to NSIS for publication. Portable mode is
unchanged. Both normal Windows packaging workflows build and test the helper
through `.github/actions/installer-payload`, sign it on signed master builds,
and verify its publisher and timestamp before embedding it. PR CI runs the
elevated scratch-directory tests without signing. The test-only fixture
executable is never packaged.

## Switches

| variable | meaning |
| --- | --- |
| `STREAMELEMENTS_CRASH_HANDLER` | `bugsplat` (default), `sentry` or `none`. Drives which handler compiles, which SDK links, and the `SE_CRASH_HANDLER_*` define the factory reads — keep the three together |
| `STREAMELEMENTS_ENABLE_WYVRN` | the Razer WYVRN integration, `ON` by default; defines `SE_ENABLE_WYVRN` |
| `SE_ENABLE_TESTS` | build the standalone ctest suite, `OFF` by default |
| `SE_ENABLE_CENTRAL_WIDGET_DECORATIONS` | `0`; compiles out the preview decorations and four host API methods. Defined on `ISENativeObsUIControlsManager.hpp` so all three guarded regions see it |

sentry-native is vendored as `deps/sentry-native.zip` and extracted by CMake
into the **build** tree; there is no unzip step to run. If
`STREAMELEMENTS_CRASH_HANDLER=sentry` and `STREAMELEMENTS_SENTRY_DSN` is empty,
CMake warns that crash reporting will be inert.

**`streamelements/Version.generated.hpp` must define
`STREAMELEMENTS_PLUGIN_VERSION`.** A placeholder is committed and CI overwrites
it — do not bump it by hand.

## Adding files

**New source files must be added by hand** to the explicit
`obs-streamelements-core_SOURCES` (113 entries) and
`obs-streamelements-core_HEADERS` (196 entries) lists in `CMakeLists.txt`.
There is no globbing. New qrc assets go in **both**
`streamelements/streamelements.qrc` and the `qt6_add_resources(...)` `FILES`
list.

## The runtime library, and a block of dead code

This project is `/MD` (`MultiThreadedDLL`), the same as libobs. Vendored
libraries must match or the link fails with `LNK4098`, which `/WX` promotes to
a hard error.

The `string(REPLACE "/MD" "/MT" ...)` block in `CMakeLists.txt` is **dead
code**: obs-studio sets the runtime through the `MSVC_RUNTIME_LIBRARY` target
property, so the flags never contain a literal `/MD` and nothing is replaced.

## Do not edit

- CMake/MSBuild output at the repository root: `qrc_streamelements.cpp`,
  `obs-streamelements-core.sln`, `*.vcxproj*`, `cmake_install.cmake`,
  `CMakeFiles/`, `RelWithDebInfo/`, `*.dir/`, `*_autogen/`. Generated,
  gitignored, and not build definitions — only `CMakeLists.txt` matters. The
  equivalent `.vcxproj`/`.sln` files under `deps/` and `CI/*/nsis/` **are**
  vendored source and are tracked.
- `deps/`, `streamelements/deps/` — vendored third-party.
- `data/locale/*.ini` other than `en-US.ini` — translated externally.

## Formatting

`.clang-format` at the root is authoritative: 8-wide tabs
(`UseTab: ForContinuationAndIndentation`), 80-column limit,
`AccessModifierOffset: -8`, brace on the next line for **function definitions
only** (everything else K&R), `PointerAlignment: Right`,
`SortIncludes: false`, `ReflowComments: false`.

Format only the files you edited:

```sh
clang-format -i -style=file -fallback-style=none <file>
```

**Never run `./formatcode.sh`** — it has no exclusions and would reformat all
of `deps/` and `streamelements/deps/`.

**Install the pre-commit hook once per clone:**
`git config core.hooksPath .githooks`. It is not installed automatically, and
a clone without it formats nothing.

`.githooks/pre-commit` formats **only the line ranges the commit touches**, then
re-stages them. That restriction is the point: the tree was formatted by older
clang-format releases, so a whole-file run with a newer one rewrites code nobody
edited — 19.1.5 reformats 225 lines of `tests/test_source_invariants.cpp`
unprompted. Line ranges keep the blast radius equal to the diff, which is why
no clang-format version is pinned. A file with unstaged changes is never
re-staged; the hook reports it and fails instead. `CLANG_FORMAT=<path>`
overrides discovery; `SE_SKIP_FORMAT=1` or `--no-verify` skips it.

`CI/check-format.sh` exists but **no workflow invokes it** — formatting is
enforced by the hook, not by the pipeline.

## CI

| workflow | what it does |
| --- | --- |
| `build.yml` | the only build pipeline: Windows (`windows-2022`) and macOS (`macos-15`, Xcode 16.4) OBS builds, release notes gate, versioning, and on master, tagging and publishing |
| `tests.yml` | the ctest suite on `windows-latest` and `macos-latest`; a red ctest blocks a PR |
| `pages.yml` | this documentation site — see below |
| `linear-issue-key.yml` | requires a Linear issue key, and surfaces `#partial` |
| `release.yml`, `upload-obs-symbols.yml`, the installer/uninstaller builds, `claude*.yml` | release plumbing and review automation |

`build.yml` pins OBS to a tag in the `CHECKOUT` env of **both** the `windows`
and `macos` jobs — keep them equal. It currently pins `31.1.0`; that choice
is a floor, for the reason given above.

It also passes a `BUILD_OPTIONS` list of `-DENABLE_*=OFF` flags meant to narrow
an artifact-only build. **Do not reuse those locally, and do not trust them
either**: `ENABLE_UI` exists in no OBS tree (checked at 32.2.1 and 33.0.1), so
the frontend is built regardless, and 15 of the 18 flags are reported as "not
used by the project" in the Windows job — the plug-in ones because that job
replaces `plugins/CMakeLists.txt`, which is what actually narrows the build.
Pre-existing and harmless; fixing it means deciding what CI should build, which
is a bigger change than it looks.

The Windows build also prepends `/wd4244` and `/wd4047` to the compiler's `CL`
environment variable. The `windows-2025-vs2026` toolchain otherwise promotes
those two third-party warnings to C2220 under `/WX`, before our own sources are
reached. Appending the suppressions through `CL` applies them to every C and
C++ compilation while leaving every other warning enabled, and requires no
edit to OBS or vendored sentry-native.

### Documentation builds

Two MkDocs sites, built by `pages.yml` from one checkout:

| config | source | published at |
| --- | --- | --- |
| `mkdocs.yml` | `docs/api/` | `/api/` — the JavaScript OBS API reference |
| `mkdocs.architecture.yml` | `docs/architecture/` | `/architecture/` — these pages |

Everything else at the top level of `docs/` is copied verbatim to the site
root *after* both builds and with `cp -n`, so a docs change can never take the
status page down. Both configs are `strict: true` with link and anchor
validation on, so a renamed heading or a moved file **fails the build** instead
of publishing a dead link. Cross-links between the two sites must therefore be
absolute `https://` URLs: each build only knows its own `docs_dir`, and a
relative path into the other site is an unresolvable link.

The toolchain is pinned (`mkdocs-material==9.7.7`) because an unpinned docs
toolchain is a supply-chain hole that runs on every push to master. To preview
locally:

```sh
pip install 'mkdocs-material==9.7.7'
mkdocs build -f mkdocs.yml                  # /api
mkdocs build -f mkdocs.architecture.yml     # /architecture
mkdocs serve -f mkdocs.architecture.yml     # live preview
```

## Git conventions

- **Never commit to `master`.** Branch and open a PR, even for a small fix.
- **Put the Linear issue key in the branch name**
  (`jacob/core-266-track-selive-releases`). master is squash-merged, so a
  branch without a key leaves the work untraceable.
- **Put `#partial` in a PR that does not finish its issue**, or Linear closes
  the issue when the first of several PRs merges.
- Conventional Commits: `fix:`, `feat:`, with scopes (`fix(ci):`).
- **Never start a commit message with `[WORKFLOW-AUTOMATION]`** — CI uses that
  prefix to recognise its own commits and skip the build.
- `RELEASE_NOTES.md` must be non-empty for a master build to tag a release.

## Related

- [Testing](testing.md) — what the suite is and how to run it.
- [Diagnostics](diagnostics.md) — the crash-backend switch in context.
