# DeSmuME QA fork

Small changes on top of upstream DeSmuME for scripted, headless test runs (driven by a harness such as the
translate-retro-game skill's `emu.py`). Upstream behaviour is unchanged unless a new flag or Lua call is used.

## Command line (Windows frontend)

| Flag | Effect |
|---|---|
| `--ini FILE` | Use FILE instead of `desmume.ini` beside the exe. One ini per run: nothing shared, runs can go in parallel. |
| `--lua FILE` | Run a Lua script once the ROM loads (no "auto-load Lua" ini setting needed). |
| `--headless` | Hide the main and Lua windows, keep emulating while unfocused, and never show a dialog: every MessageBox (ROM load errors, `gui.popup`, ...) is logged to stdout as `[POPUP] title: text` and answered with the choice that keeps going (No / Cancel / OK), crash dialogs are off, and a ROM that fails to load exits with code 4. |

Existing flags that scripted runs want: `--disable-limiter`, `--jit-enable`, `--disable-sound`.

## Lua

- `memory.registerexec` hooks fire under the JIT too (previously interpreter only). Compiled blocks pick up hook
  changes at the next frame.
- `savestate.save(path)` / `savestate.load(path)` accept a file path as well as a slot number.
- `gui.savepng(path[, "top"|"bottom"])` writes the screen straight to PNG.
- `emu.skipframe()` requests the core's frame skip (drops frame n+1's 3D and frame n+2's 2D; no-op and returns
  `false` while display capture is active), so `--lua` runs can skip unshot frames like the native driver.

## desmume-headless.exe

A second, console-only exe for scripted runs (`desmume/src/frontend/headless/`): the core and the Lua engine with no
window, display, sound, GPU driver or ini. It loads the ROM with the Windows frontend's default settings and runs
the same frames: shots, savestates and RAM match `DeSmuME.exe --headless` byte for byte (checked on routes, state
loads, mashing, Lua probes and `--interp`, with the RTC pinned, see below). Self-contained (Lua linked in).

```
desmume-headless ROM --out DIR [--saves DIR] [--timeout S] [--interp]
    [--route FILE] [--frames N] [--shot-every N] [--shots a,b] [--state-in S] [--state-out S] [--state-every N]
    [--mash N] [--mash-hold N] [--mash-key K]
desmume-headless ROM --out DIR --lua SCRIPT [--saves DIR] [--timeout S] [--interp]
```

- Native driver (no `--lua`): plays a route (`FRAMES BUTTONS` lines) or N frames, writes `fNNNNNN.png`,
  `final.png`, `log.txt` and states, then exits 0. It draws only the frames it shoots or saves (the core's frame
  skip, never while display capture is on), so long routes cost little more than the CPUs.
- `--lua`: runs the script like `DeSmuME.exe --lua`, starting after the first frame as the GUI does;
  `gui.savepng` reads the core's framebuffer. The script ends the run with `os.exit`. Every frame is drawn unless
  the script calls `emu.skipframe()`.
- `--interp`: the interpreter instead of the JIT (exec hooks see every call).
- Battery saves go to `--saves` (default `--out`); exit 0 ok, 2 error, 124 timeout.

Also in the core (both exes): resetting the JIT clears only the block-table entries the JIT filled instead of
walking all 64 MB of it (sized for DSi RAM), so a run no longer holds those 64 MB.

## Build (Windows, Visual Studio 2022 or later)

```
msbuild desmume/src/frontend/windows/DeSmuME.sln /p:Configuration="Release Fastbuild" /p:Platform=x64
```

- If the build fails with `'un7z_and_touch.bat' is not recognized`, unset `NoDefaultCurrentDirectoryInExePath` in
  that shell first.
- Ship the exe with `desmume/src/frontend/windows/.libs/x64/lua51.dll` and `lua5.1.dll` beside it (unpacked by the
  build); no separate Lua download needed.
- Don't run it from the system temp directory: DeSmuME switches to a per-user settings path there and crashes at start.
- desmume-headless: `msbuild desmume/src/frontend/headless/desmume-headless.vcxproj /p:Configuration=Release
  /p:Platform=x64 /p:PreferredToolArchitecture=x64` → `desmume/src/frontend/headless/bin/` (the 64-bit toolchain:
  the 32-bit linker runs out of heap on its whole-program pass).
- To compare two builds frame for frame, build both with `CL=-DQA_FIXED_RTC`: the clock then starts at
  2009-01-01 and follows emulated frames instead of the host's, so runs repeat exactly. Not for release builds.

## Known

- With the JIT, a few games show a grey screen after loading a state until the next input or redraw; the
  interpreter (no `--jit-enable`) renders at once. Same as upstream.

License: GPL-2.0-or-later, as upstream.
