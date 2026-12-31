# Far Cry 2: Jackal Fix for FCSE

This fork builds [Far Cry 2: Jackal Fix](https://github.com/TGP482/FC2-JackalFix) as a plugin for
[FCSE](https://github.com/jbebe/farcry-sdk/tree/main/tools/FCSE), the SKSE-style loader that hosts
several Far Cry 2 mods at once. The fixes are the same code as upstream's. For what they do, see
upstream's [README](https://github.com/TGP482/FC2-JackalFix/blob/main/README.md).

The FCSE support began as [upstream PR #5](https://github.com/TGP482/FC2-JackalFix/pull/5) by
[@jbebe](https://github.com/jbebe). This fork brings it up to date and keeps it there.

## Install

1. Install [FCSE](https://github.com/jbebe/farcry-sdk/releases?q=fcse) and start the game with `FCSE.exe`.
2. Download `FC2JackalFix-FCSE.zip` from [Releases](https://github.com/TheWeion/FC-JackalFix-FCSE/releases) and extract it into the game
   folder, so `FC2JackalFix.dll` ends up in `bin\plugins\`.

> [!WARNING]
> Install this build or upstream's `.asi` build, not both.

The plugin loads only under an FCSE that uses the plugin API version it was built against. Each
release says which FCSE release that is.

## Differences under FCSE

- **Settings live in `bin\fcse.ini`** under `[FC2JackalFix]`. They also appear on FCSE's Mod
  Configuration Menu instead of the Jackal Fix page and the F10 panel. A change applies straight away.
- **Hooks and byte patches go through the loader**, so FCSE can report which mod owns a site when
  two mods hook the same one.
- **Large Address Aware is dropped.** `FCSE.exe` is already linked with the flag.
- **The update check is dropped.** It offers the `.asi` release, which is not the build installed here.
- **The Debug keys are typed in**, as a key name such as `F1` or `NUMPAD5`. As upstream, the Debug settings are ignored in multiplayer.
- **Internal Resolution X and Y are typed in** rather than chosen as a percentage of the window.
- **Settings keep upstream's ranges, and each option is a fixed choice.** FCSE stores a choice by its
  label, so a hand-edited value that is not one of the choices falls back to the default.

## How the fork stays current

`.github/workflows/sync-upstream.yml` runs every hour and does the following:

1. Merges upstream `main`. The FCSE build is layered on through `premake5-fcse.lua`,
   `source/fcse/` and `external/fcse/`. The only upstream code it touches is three `#ifdef FCSE_BUILD`
   blocks, in `custombinds.ixx`, `debug.ixx` and `hudfixes.ixx`.
   The first two hook the input signal dispatcher at its first instruction, where FCSE lets several
   hooks share an address. That leaves alone the bytes other mods search for, such as Inventory
   Overhaul and Flashlight. The third leaves the HUD page as the game draws it while Inventory
   Overhaul's notebook is open, since its pages are drawn on that page.
2. Vendors `fcse_api.h` from the newest `fcse-*` release (`tools/fcse/update_fcse_api.sh`).
3. Regenerates the FCSE settings table and module list from upstream's `settings.ixx`,
   `jackalfixmenu.ixx`, `FC2JackalFix.ini` and `dllmain.cpp` (`tools/fcse/generate.py`).
4. Builds both the `.asi` and the FCSE plugin. `main` moves only if the build passes.
5. When upstream has published a release `Vn`, publishes `Vn-FCSE` here.

If a step fails, `main` stays where it was and the workflow opens the issue **Upstream sync needs
attention**.

### Building locally

```
python tools/fcse/generate.py
premake5 vs2026 --file=premake5-fcse.lua
msbuild build/FC2JackalFix.slnx /p:Configuration=Release /p:Platform=Win32
```

The output is `bin\fcse\FC2JackalFix.dll`. Set `FC2DIR` to the game folder and the build copies the
plugin into `bin\plugins\`.
