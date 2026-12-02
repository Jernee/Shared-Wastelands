# Building Shared Wastelands on Windows (HG-1 test build)

This builds the **plugin DLL** with the one-condition HG-1 fix. You only need the DLL to test the fix; the loader, world server, address tables and `.mod` files stay as they are.

The plugin must be built with the **Visual Studio 2010 (v100) x64 compiler**. A newer Visual Studio cannot substitute: the plugin passes `std::string` and STL containers into Kenshi, which was built with VS2010, so a different STL ABI crashes or corrupts the game.

## What you need

- Windows 10/11 x64.
- Visual Studio 2010 SP1 (Express for C++ or Professional) **or** the VS2010 compiler from the Windows SDK 7.1.
- Windows SDK 7.1 (or the SDK 7.0A that ships with VS2010).
- Boost 1.60 **headers** (no Boost build needed).
- Python 3 on PATH (the build's import gates call `python`).
- About 10 GB free.
- Your Kenshi install (for the import gate).

## Step 1 — Check for the v100 compiler

Open Command Prompt and run:

```bat
dir "C:\Program Files (x86)\Microsoft Visual Studio 10.0\VC\bin\amd64\cl.exe"
dir "C:\Program Files (x86)\Microsoft SDKs\Windows\v7.1\Include\um\windows.h"
```

If the first is missing, install **Visual Studio 2010 SP1** (Express for C++ is enough; Professional/Ultimate also work).
If the second is missing, install **Windows SDK 7.1** (the ISO from Microsoft: `GRMSDKX_EN_DVD.iso`). If you only have the SDK that came with VS2010, `v7.0A` is usually enough; use it in Step 2.

A modern Visual Studio 2019/2022 installation alone is **not** enough.

## Step 2 — Create the toolchain folder the build expects

The repo's `tools\vc2010-env.bat` hardcodes `C:\tools\vc2010`. Open an **Administrator** Command Prompt:

```bat
mkdir C:\tools\vc2010
mklink /J C:\tools\vc2010\VC "C:\Program Files (x86)\Microsoft Visual Studio 10.0\VC"
mklink /J C:\tools\vc2010\SDK "C:\Program Files (x86)\Microsoft SDKs\Windows\v7.1"
```

If you are using the SDK that came with VS2010, use `v7.0A` instead of `v7.1`:

```bat
mklink /J C:\tools\vc2010\SDK "C:\Program Files (x86)\Microsoft SDKs\Windows\v7.0A"
```

Check both:

```bat
dir C:\tools\vc2010\VC\bin\amd64\cl.exe
dir C:\tools\vc2010\SDK\Include\um\windows.h
```

Both must exist. If `bin\amd64\cl.exe` is still missing, the VS2010 install did not include the x64 compiler; install Windows SDK 7.1 and point `C:\tools\vc2010\VC` at the SDK's `Microsoft Visual Studio 10.0\VC` folder instead.

## Step 3 — Boost 1.60 headers

Download:

```
https://archives.boost.io/release/1.60.0/source/boost_1_60_0.zip
```

Extract it so the repo contains:

```
Shared-Wastelands\reference\boost_1_60_0\boost\...
```

Only the headers are used; do not run `b2`.

If you put Boost somewhere else, set `COOP_BOOST` to that folder before building:

```bat
set COOP_BOOST=C:\path\to\boost_1_60_0
```

## Step 4 — Python

In Command Prompt:

```bat
python --version
```

It must print Python 3.x. If it opens the Microsoft Store, install Python 3 from python.org and tick **Add python.exe to PATH**.

## Step 5 — Get the branch

Download the branch ZIP:

```
https://github.com/Jernee/Shared-Wastelands/archive/refs/heads/hg1-hotfix.zip
```

Extract it (for example to `C:\code\Shared-Wastelands`), or clone:

```bat
git clone -b hg1-hotfix https://github.com/Jernee/Shared-Wastelands.git
```

## Step 6 — Point the build at your Kenshi install

The import gate in `src\coop-plugin\build.bat` uses:

```
C:\Program Files (x86)\Steam\steamapps\common\Kenshi\MyGUIEngine_x64.dll
```

If your Kenshi is installed elsewhere, open `src\coop-plugin\build.bat`, find the line:

```bat
set GAMEMYGUI=C:\Program Files (x86)\Steam\steamapps\common\Kenshi\MyGUIEngine_x64.dll
```

and change it to your real path. You can find it with:

```bat
dir /s /b "C:\Program Files (x86)\Steam\steamapps\common\Kenshi\MyGUIEngine_x64.dll"
```

## Step 7 — Build

Open a normal Command Prompt, go to the repo, and run:

```bat
cd /d C:\code\Shared-Wastelands
src\coop-plugin\build.bat
```

The script sets up VS2010, runs the offline test suite (step 0 — it must pass), then compiles and links:

- `src\coop-plugin\SharedWastelands.dll` — the mod
- `src\kenshi-loader\SharedWastelandsLoader.dll` — the loader

It takes about 7–15 minutes. Do not close the window.

### If it fails

- **`cl.exe` not found** → Step 1 or 2 is wrong; check both `dir` commands.
- **`boost/...` not found** → Step 3 is wrong, or `COOP_BOOST` is not set.
- **`MyGUIEngine_x64.dll is not at ...`** → Step 6; fix `GAMEMYGUI`.
- **offline test failed** → copy the last 40 lines of the build output; the DLL was not built, so do not install anything.

## Step 8 — Install the DLL

Find the installed mod folder:

```bat
dir /s /b "C:\Program Files (x86)\Steam\steamapps\common\Kenshi\SharedWastelands.dll"
```

If that finds nothing, search the Workshop folder:

```bat
dir /s /b "C:\Program Files (x86)\Steam\steamapps\workshop\content\233860\3812821104\SharedWastelands.dll"
```

Back up the existing DLL:

```bat
copy "PATH\SharedWastelands.dll" "PATH\SharedWastelands.dll.bak"
```

Copy the newly built DLL over it:

```bat
copy "C:\code\Shared-Wastelands\src\coop-plugin\SharedWastelands.dll" "PATH\SharedWastelands.dll"
```

Launch Kenshi, enable the mod as before, and host/join. To revert, rename `SharedWastelands.dll.bak` back to `SharedWastelands.dll`.

## Notes

- Only the plugin DLL is needed for this hotfix. Leave the loader, world server, address tables, `Shared Wastelands.mod` and `_Shared Wastelands.info` alone.
- The build produces a release DLL. It is unsigned but loaded by the existing loader.
- If Windows Defender quarantines the locally built DLL, restore it; it is your own build.
- HG-1 only changes NPC copies. Player-character copies keep the old combat window until the full combat-playback work in the review.
- If you want the full player package (Setup exe, server, installer), that is a separate, longer build (`src\coop-store\build.bat`, the installer, then `tools\build-package.ps1`). You do not need it to test this fix.
