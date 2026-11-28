# Handover

Everything a developer or coding agent needs to continue this project on another computer, without the
previous machine, its local files or any conversation history. State as of **2026-11-28**, after the v0.4.12 release.

Read with: [README](../README.md) (the product), [AGENTS.md](../AGENTS.md) (rules for agents),
[development.md](development.md) (code layout, design decisions, releases),
[hardware-checks.md](hardware-checks.md) (every hand check and its result), [planned.md](planned.md)
(designs not built yet).

## 1. Getting started on another computer

### 1.1 Software

| What | Version used | Needed for |
|---|---|---|
| Windows 10 or 11, x64 | Windows 11 | everything: the app is Windows-only |
| Visual Studio 2026 (Community is enough) with **Desktop development with C++** and **C++ CMake tools for Windows** | MSVC 14.50, bundled CMake 4.2.3 | building; `CMakePresets.json` needs CMake ≥ 4.2 and the `Visual Studio 18 2026` generator |
| Git | any recent | cloning; keep the default `core.autocrlf=true` on Windows |
| GitHub CLI `gh` | any recent | optional: issues, PRs, releases |
| An NVIDIA GPU with its driver | reference card: RTX 4070 | only hardware checks; see 1.4 |
| Windows optional feature **Graphics Tools** (`dxcap.exe`) | — | only the forced driver-reset checks |

No package manager and no download step: the three libraries are vendored in `third_party/`
(Dear ImGui 1.92.9b with its Win32 and DX11 backends, doctest, nlohmann/json 3.12.0), and the NVIDIA
libraries (`nvml.dll`, `nvapi64.dll`) are loaded at run time from System32, where the driver installs
them. No NVIDIA SDK is needed to build.

### 1.2 Build and test

`cmake` is not on `PATH` outside a Developer PowerShell; use the copy inside Visual Studio. With a
default installation of Visual Studio 2026 Community:

```powershell
git clone https://github.com/Rovey/gpu-auto-optimizer.git
cd gpu-auto-optimizer
$bin = "$env:ProgramFiles\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
& "$bin\cmake.exe" --workflow --preset ci      # configure, build Release, run both test suites
```

A machine without the IDE can use **Build Tools for Visual Studio 2026** (`https://aka.ms/vs/18/stable/vs_buildtools.exe`,
workloads `Microsoft.VisualStudio.Workload.VCTools` with the CMake component); its CMake is in
`${env:ProgramFiles(x86)}\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin`.
The 0.4.10 release candidate was built that way on the test PC (CMake 4.3.1, MSVC 14.52) with the same result.

Expected: the build ends without warnings (everything is `/W4 /WX`), and CTest reports
`100% tests passed, 0 tests failed out of 2` (`core_tests` and `app_tests`). The executables are in
`build\Release\`: `gao.exe` (command line) and `GpuAutoOptimizer.exe` (window, tray, watchdog).

Other presets (see [development.md](development.md#build-and-test)):

```powershell
& "$bin\cmake.exe" --preset default; & "$bin\cmake.exe" --build --preset debug; & "$bin\ctest.exe" --preset debug
& "$bin\cmake.exe" --preset asan;    & "$bin\cmake.exe" --build --preset asan;  & "$bin\ctest.exe" --preset asan
```

The ASan tests need the MSVC `bin\Hostx64\x64` folder on `PATH` first, or the test binary fails to start
with `0xc0000135`; `.github/workflows/ci.yml` (job `asan`) shows how to find that folder with `vswhere`.

CI runs the `ci` workflow preset and the ASan job on `windows-2025` for every PR and every push to `main`.

### 1.3 Pictures of the real window

`GpuAutoOptimizer.exe --demo` plays a run in the window without touching the card or any file
(`--demo=run` skips the busy-card question). It refuses to start elevated. `tools/window-shot.ps1` starts
it, sizes the window and takes pictures of **that window only** with `PrintWindow`:

```powershell
Set-ExecutionPolicy -Scope Process Bypass
& .\tools\window-shot.ps1 -Exe .\build\Release\GpuAutoOptimizer.exe -Prefix .\out\shots\run -Mode '--demo=run' -At @(9, 28, 88)
```

Expected: one line `N s: PrintWindow WxH` per time and `closed`; the PNGs `out\shots\run-9.png` etc.
The window needs a signed-in desktop: started over SSH or from a scheduled task (session 0) the program
ends at once with exit code 1, and the script says so.
Never take pictures of the whole screen: other windows (mail, chats) end up in them.

### 1.4 What needs an NVIDIA GPU

| Without a GPU (any Windows PC, CI) | With an NVIDIA GPU |
|---|---|
| building, `core_tests`, `app_tests`, ASan tests | `gao --status`, `--probe`, `--busy`, `--curve` (read only, not elevated) |
| | everything that writes to the card, elevated: runs (`--optimize`, `--undervolt`, the window's Optimize), `--apply`, `--reset`, `--set-core`, `--curve-flatten`, `--fan`, `--boot on` |
| `GpuAutoOptimizer.exe --demo` (the window starts without a card; the demo touches none) | `gao --stress <s>`, the tray watchdog, `tools/hwchecks.ps1` |

Hardware changes are checked by hand per [hardware-checks.md](hardware-checks.md) and recorded there;
AGENTS.md lists the targeted tests that take minutes instead of a 40-minute run.

### 1.5 Windows settings worth knowing

- **Elevation.** Commands that write to the GPU need an elevated shell; the window asks through UAC.
  The demo and the pictures must run *not* elevated.
- **Script policy.** `Set-ExecutionPolicy -Scope Process Bypass` before the scripts in `tools/`.
- **Local folders.** `build/`, `build-asan/` and `out/` are ignored; `out/` is the place for logs,
  pictures, test packages and extra worktrees.
- **The installed app.** A build that saves a tune while apply-at-logon is on replaces the copy in
  `C:\Program Files\GpuAutoOptimizer` (`The copy that starts at logon was updated`). After testing, put
  the release back with that release's own `gao --boot on`.

### 1.6 Working on real hardware: rules learned the hard way

- **Save `%ProgramData%\GpuAutoOptimizer\gao.json` first.** A run replaces the saved tune as soon as its
  overclock step ends.
- **A search can crash the PC.** The searches cross the card's edge on purpose. Usually that is a driver
  reset (a few seconds of black screen), but on GTX 10 cards a reset at a high clock has ended in a blue
  screen (DPC_WATCHDOG_VIOLATION), and an edge test once restarted the owner's PC. Say so before starting
  one on someone's machine, never chain risky tests unattended, and keep full runs for times when nobody
  needs the machine.
- **Other programs on the card skew the scores.** Even an idle editor that draws with the GPU cost 8 % in
  one series of tests. `gao --busy` must print `none`. The NVIDIA app's Instant Replay records while the
  app's window is open (about -2 %): run from the command line with the window closed.
- **Do not switch on "Automatic Tuning" in the NVIDIA app.** It starts its own scan that restarts itself
  and that this app cannot stop.
- **A killed tray app leaves the fans at their last manual speed.** Exit it from its tray menu; after a
  kill, `gao --fan auto` hands the fans back to the driver.
- **Do not `tail -F` a log that an elevated script still writes:** it held the file and made the script's
  `Add-Content` fail. Poll for a `DONE` marker instead (as `tools/hwchecks.ps1` writes).
- **Commit before applying a temporary test patch.** Undoing the patch with `git checkout -- <file>` also
  wipes uncommitted work in the same file.
- **Run the CLI from the classic console (`conhost`), not Windows Terminal,** for long runs on a weak
  card: Windows Terminal draws with the GPU and can stop updating during a run (#91). Every run
  is also written to `%ProgramData%\GpuAutoOptimizer\run.log`.

## 2. Current project state (2026-11-28)

- **Latest release:** `v0.4.12`, published 2026-11-28: the annotated tag on `10e4730` "Release 0.4.12
  (#106)". Version in `src/core/version.hpp`: `0.4.12`. The executables are unsigned; the release has the
  zip, its `.sha256` and a build provenance attestation.
- **Previous releases:** `v0.4.11`, published 2026-11-22, the tag on `9dde3dc`; `v0.4.10`, published 2026-11-21, the
  tag on the merge commit `7124045`.
- **Pre-releases of 0.4.10:** `v0.4.10-rc1`, `-rc2` and `-rc3` stay published with their tags.
- **Releases** are built by `.github/workflows/release.yml` from a `v*` tag that matches `version.hpp`,
  into a **draft** release; publishing is manual. A release branch with commits that the docs cite by hash
  is merged with a **merge commit**, as #95 was.
- **`main` after the release:** `git log --oneline v0.4.12..origin/main` lists what is not in a release yet.
- **`tools/window-shot.ps1`** (section 1.3) now says so when the program ends at once, as it does in a
  session without a desktop, instead of waiting for a window.

### 2.1 What v0.4.10 to v0.4.12 did not show on hardware

The checks are recorded in [hardware-checks.md](hardware-checks.md) (110 to 117 for v0.4.10; 118 and 119 for v0.4.11; 120 to 122 for v0.4.12).
Covered by unit tests and not seen on a real card:

- the "GPU could not be reached" advice, the skipped put-back after a stop on such a card, and the crash
  journal's `RECOVERY FAILED` and `GPU UNREACHABLE` verdicts: no GPU loss was provoked after these changes;
- the three check 112 fixes on a card that is hot at stock: no such card was available;
- the v0.4.10 code on the reference RTX 4070 (its six-profile run was with the code from before #93);
- in v0.4.11, the last-round allowance of #97: no run in check 118 needed it, and no hot GTX 10 card was
  available.

Also not seen for v0.4.11: the real FanControl holding the fans (check 119 used a harmless program with its
name), the wording for a card too hot at stock with another fan program, and a run or a GPU write with the
release zip itself (it was started on the test PC with `--version` and `--status` only).

Not seen for v0.4.12: #102 and #103 on an RTX card (checks 120 and 121 ran on a GTX 1060); a fan call that
fails by itself with the #103 fix (check 121 injected the failure); a result kept after a driver reset; the
reconnecting step in profiles other than Undervolt (unit tests only); **Not kept** under the normal rule (check
120 used a test build that rejects every result); and the update from 0.4.11 through the window's button and
into Program Files (check 122 updated a test folder with `gao --update`, the same install code).

#84 stays open for its last criterion: tolerances backed by the scatter of a hot card, which needs a card
whose stock measurement completes hot (check 112 could not). Builds from before `97d9bf2` (`0.4.10-rc1`,
`-rc2`, `0.4.10-check112`) were not offered the final 0.4.10; v0.4.11 has a higher number, so they are
offered that.

### 2.2 Open issues and pull requests

`gh issue list` and `gh pr list` are the current lists; this document does not repeat them.

### 2.3 Branches that stay on origin

| Branch | Why it stays | Next |
|---|---|---|
| `main` | The trunk | — |
| `test/check112` | The source of the private `0.4.10-check112` test build; `docs/hardware-checks.md` check 111 cites build `f2b235e`, which exists only on this branch | Keep while that citation needs to resolve |

Release and fix branches are deleted once their content is on `main`; the tags keep the release commits,
and the heads of merged PRs stay reachable on GitHub as `refs/pull/<n>/head`.

## 3. Where the history lives

All decisions are in the repository: product design decisions in
[development.md](development.md#design-decisions), hand checks and their numbers in
[hardware-checks.md](hardware-checks.md), designs not built yet in [planned.md](planned.md), and the
reasoning of each change in its PR. Nothing in a local folder or conversation is needed to continue.
Deliberately not in the repository: test packages and messages for testers, raw logs from testers'
machines and from private test PCs (they contain personal details), and the build outputs in `out/`.

## 4. UX redesign: outcome

- **The visual rebuild was dropped** (owner's decision, 2026-11-22): the new layout, design system, sidebar
  and motion were not enough of an improvement over the current window for their size and risk.
- **The three additions kept from it are done, inside the current layout:** a clear verdict on a result
  (the amber `Not kept` screen) and a driver reset shown during a run (`The driver was reset:
  reconnecting`) were built in #102 (check 120); the profile cards already had one goal line each.
- **The proposal branch `design/ux-redesign` was deleted** (owner's decision, 2026-11-28). Nothing of the
  redesign is open.

## 5. Exact steps on a new computer

1. Install the software of 1.1.
2. `git clone https://github.com/Rovey/gpu-auto-optimizer.git` and `cd gpu-auto-optimizer`.
3. `& "$bin\cmake.exe" --workflow --preset ci` (1.2): expect 2 of 2 test suites passed.
4. `git fetch origin` and look at the branches of 2.3 (`git branch -r`).
