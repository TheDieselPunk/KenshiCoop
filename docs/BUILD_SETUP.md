# Build setup

How to build `KenshiCoop.dll` and `prototest.exe`, and how to run the tests.
Checked on Windows 11 with VS2022 Build Tools on 2026-12-22. In-game steps
(Parts C-E) were checked against the scripts only, not run.

All commands are Git Bash, from the repo root, unless marked otherwise.

## Part A - Toolchain

KenshiLib plugins must be compiled with the Visual C++ 2010 (v100) x64 compiler.
You need:

- MSBuild from Visual Studio 2022 or its Build Tools.
- The VC++ 2010 x86 and x64 runtimes (`cl.exe` needs `msvcr100.dll`).
- Git LFS, and 7-Zip for the portable toolchain below.
- The v100 compiler and Windows SDK 7.1: either installed in their standard
  paths, or the portable copy described next.

### Portable v100 toolchain (nothing installed)

The build scripts look in the standard install paths, then in `..\kc_tc` beside
the repo. `KENSHICOOP_VS10` and `KENSHICOOP_SDK71` override both.

Download from Microsoft:

| File | SHA-256 |
|---|---|
| [GRMSDKX_EN_DVD.iso](https://download.microsoft.com/download/F/1/0/F10113F5-B750-4969-A255-274341AC6BCE/GRMSDKX_EN_DVD.iso) (SDK 7.1 x64, 599 MB) | `9f495e52f33d68125277cbca3565ce57904af7d506758a14691fa6e2479ad65c` |
| [VC-Compiler-KB2519277.exe](https://download.microsoft.com/download/7/5/0/75040801-126C-4591-BCE4-4CD1FD1499AA/VC-Compiler-KB2519277.exe) (VC++ 2010 SP1 compiler, 127 MB) | `46497a249dac03f8a6d6b4f4a737546246752ca751ae16c34127a1d784232645` |

Put both in `../kc_tc/dl`, then unpack (`msiexec /a` only extracts files). Keep
the repo's parent folder path under about 45 characters: past Windows' 260-character
limit `msiexec` unpacks only part of the files and exits with 67.

```bash
mkdir -p ../kc_tc/dl && cd ../kc_tc/dl
Z="/c/Program Files/7-Zip/7z.exe"
"$Z" x -y -okb VC-Compiler-KB2519277.exe 'vc_stdx86*' 'vc_stdamd64*'
"$Z" x -y -osdk GRMSDKX_EN_DVD.iso Setup/WinSDKBuild_amd64 Setup/WinSDKWin32Tools_amd64 Setup/WinSDKTools_amd64
for m in kb/vc_stdx86 kb/vc_stdamd64 sdk/Setup/WinSDK{Build,Win32Tools,Tools}_amd64/*.msi; do
  m="${m%.msi}"
  MSYS2_ARG_CONV_EXCL='*' msiexec.exe /a "$(cygpath -w "$PWD/$m.msi")" /qn "TARGETDIR=$(cygpath -w "$PWD/out/$(basename "$m")")" || echo "FAILED ($?): $m"
done
cd .. && mkdir -p vs10 sdk71 msbuild
cp -r "dl/out/vc_stdx86/Program Files/Microsoft Visual Studio 10.0/." vs10/
cp -r "dl/out/vc_stdamd64/Program Files(64)/Microsoft Visual Studio 10.0/." vs10/
for p in dl/out/WinSDK*; do cp -r "$p/Program Files/Microsoft SDKs/Windows/v7.1/." sdk71/; done
for p in dl/out/vc_std*; do cp -r "$p/Program Files/MSBuild/." msbuild/; done
```

A real install registers MSBuild's v100 task DLLs in the GAC. The portable copy
has to load them by path instead:

```bash
cd msbuild/Microsoft.Cpp/v4.0
find . -name '*.targets' -print0 | xargs -0 sed -i -E \
  -e 's/AssemblyName="Microsoft\.Build\.CppTasks\.Common,[^"]*"/AssemblyFile="$(VCTargetsPath10)Microsoft.Build.CPPTasks.Common.dll"/I' \
  -e 's/AssemblyName="Microsoft\.Build\.CppTasks\.(x64|Win32|Itanium),[^"]*"/AssemblyFile="$(VCTargetsPath10)Platforms\\\1\\Microsoft.Build.CPPTasks.\1.dll"/I'
cp Microsoft.Build.CPPTasks.Common.dll Platforms/x64/
```

### Dependencies

Both are git-ignored. The versions matter:

```bash
# KenshiLib import libs + Boost 1.60 (Git LFS)
git clone https://github.com/BFrizzleFoShizzle/KenshiLib_Examples_deps third_party/KenshiLib_deps
git -C third_party/KenshiLib_deps checkout b566d74
(cd third_party/KenshiLib_deps/boost_1_60_0 && /c/Windows/System32/tar.exe -xf boost.zip)

# KenshiLib v0.4.1 headers over the 0.4.0 ones in that repo
git clone https://github.com/BFrizzleFoShizzle/KenshiLib ../kc_tc/kl_src
git -C ../kc_tc/kl_src archive v0.4.1 Include | tar -x -C third_party/KenshiLib_deps/KenshiLib

# ENet 1.3.18 + both patches
git clone --depth 1 -b v1.3.18 https://github.com/lsalzman/enet third_party/enet/enet
git apply third_party/enet/patches/0001-enet-c89-for-loops.patch
git apply third_party/enet/patches/0002-enet-socket-hooks.patch
```

Why 0.4.1 headers: `EngineProbe.cpp` needs the `CraftingItem` definition, which
no version of the deps repo has. KenshiLib also moved `CombatClass.h` into
`combat/`; `third_party/vc10_compat/kenshi/CombatClass.h` forwards the old path.
The upstream author's exact KenshiLib version is not recorded anywhere.

The environment variables from the deps repo's `Setup.bat` are not needed by
`build_plugin.cmd`. Building from the Visual Studio IDE does need them, plus an
installed (not portable) toolchain.

## Part B - Build

```bash
cmd //c scripts\\build_plugin.cmd Release   # the player DLL
cmd //c scripts\\build_plugin.cmd           # Harness: the same + the scenario runner
cmd //c scripts\\build_prototest.cmd && ./dist/prototest.exe
```

- The DLL lands in `src/plugin/x64/<Config>/KenshiCoop.dll`.
- `build_plugin.cmd` with no argument builds **Harness**, the test build. Never
  hand that one to players.
- `prototest` checks the wire format, hashing, interpolation and save receiver.
  It needs neither the game nor KenshiLib. Baseline on v0.59.1: 585/585.
- `build_netsim.cmd`, `build_tunneltest.cmd` and `tools/devkit/replay/build.cmd`
  do not know about `..\kc_tc`. The first two need a standard install; the last
  takes `VS10` and `SDK` variables.

### Known errors

| Error | Cause |
|---|---|
| `cl.exe` exits `-1073741515` | VC++ 2010 runtimes missing |
| MSB4062, `SetEnv` task could not be loaded | the `AssemblyFile` step above was skipped |
| C1083 `kenshi/CombatClass.h` | `third_party/vc10_compat` is not first in `INCLUDE` |
| C2027 undefined type `CraftingItem` | KenshiLib headers older than 0.4.1 |
| LNK1107 on `KenshiLib.lib` | Git LFS pointer file: run `git lfs pull` in the deps repo |

## Part C - Install into Kenshi

RE_Kenshi must be installed first
([Nexus](https://www.nexusmods.com/kenshi/mods/847), needs an account).

```bash
cmd //c scripts\\deploy.cmd "G:\\SteamLibrary\\steamapps\\common\\Kenshi" Release
```

Both arguments are optional: the default is the `C:` Steam path and Harness.
Then enable **KenshiCoop** in Kenshi's Mods tab and look for
`KenshiCoop loaded!` in `RE_Kenshi_log.txt`.

Settings come from `coop_config.json` next to the DLL. `KENSHICOOP_*` environment
variables override it; `src/plugin/core/Config.cpp` is the full list.

Two experimental options, both off by default:

- `"syncedFights": 1` (`KENSHICOOP_SYNCED_FIGHTS`): NPC copies in a fight stand
  where their owner has them and play its animations. Only the host's value
  counts. NPCs that attack one of your own characters keep the normal path on
  your PC, because their local swings decide the damage.
- `"animSync": 1` (`KENSHICOOP_ANIM`): shares the animations of every body. Set it
  on every PC. It made `npc_sync` choppier (see KNOWN_BUGS).

## Part D - Two-client tests on one PC

The runner needs no mouse or keyboard: it gets past the launcher, runs a scripted
scenario in both games, takes screenshots and judges the logs. The game windows
are visible but hand the focus back.

Use two copies of the game, so tests never touch the install you play on:

```bash
G="G:\\SteamLibrary\\steamapps\\common\\Kenshi"
cmd //c scripts\\setup_join_install.cmd "$G"                                  # -> %USERPROFILE%\Kenshi-Join
cmd //c scripts\\setup_join_install.cmd "$G" "%USERPROFILE%\\Kenshi-Host"
```

About 12 GB each. Both `settings.cfg` files must contain `User save location=1`:
the games then use `%LOCALAPPDATA%\kenshi\save` instead of `<install>\save`. The
setup script adds it only if `settings.cfg` already exists, so start each copy
once and run it again, or add the line by hand. Enable KenshiCoop in both copies.

Then, in PowerShell:

```powershell
$env:KENSHICOOP_HOST_DIR = "$env:USERPROFILE\Kenshi-Host"    # default: the C: Steam path
cmd /c scripts\build_plugin.cmd
cmd /c scripts\deploy.cmd
powershell -ExecutionPolicy Bypass -File scripts\run_test.ps1 -Scenario coop_presence
powershell -ExecutionPolicy Bypass -File scripts\regress.ps1 -Tier smoke -SkipBuild
```

- A scenario takes about 2 minutes. `regress.ps1` without `-SkipBuild` builds and
  deploys first; `dev_cycle.ps1` does build, deploy and one test.
- Results land in `tools/test-runs/<stamp>/`; the exit code is 0 on PASS.
- `run_test.ps1` restores fixture saves over `%LOCALAPPDATA%\kenshi\save\<name>`
  with `robocopy /MIR`. If your own game keeps its saves there, **back them up
  first**. Fixture names (`c`, `sync`, `camp`, ...) are the folders in
  `fixtures/saves`.
- A run closes games started from the two test copies, no others. It refuses to
  start while another Kenshi is running.

## Part E - Scenarios

Scenarios are compiled into the Harness DLL (`src/plugin/test/`) and listed with
their save, timeouts and pass rules in `scripts/scenarios.psd1`. To add one:

1. Subclass `coop::Scenario` in the matching `src/plugin/test/Scenario*.cpp`.
2. Register it with the others in that folder, under its `KENSHICOOP_SCENARIO` name.
3. Add its entry to `scripts/scenarios.psd1`.
4. Rebuild Harness, deploy, and run it with `run_test.ps1 -Scenario <name>`.
