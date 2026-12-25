# SkyRE: game executable

Tools that build a working Skyrim Special Edition executable on your own machine, from the source code in
[skyre](https://github.com/skyre-project/skyre) and your own copy of the game. Windows only.

Most of the code in skyre and here was written by AI models working from the executable, and checked by tools; see
skyre's README for what that means for its state.

- **Kept apart on purpose.** skyre holds source code only. Building an executable from it lives here, in its own
  repository.
- **The source is a submodule.** It sits in `skyre/`, pinned to a commit of skyre's main. Clone with
  `git clone --recurse-submodules`, or run `git submodule update --init` after cloning.
- **Nothing of the game is here.** No executables, no game files, no game bytes. What the build needs from the game is
  read from your own copy on your own machine, and everything it produces stays in the git-ignored `.local/` and
  `out/` folders. **Never share the executable, or anything else the build produces.**
- **You need the game.** Your own copy of Skyrim Special Edition, `SkyrimSE.exe` version 1.7.104.

## What the build does

1. **Check your exe** (`tools/extract.py`). The templates below say exactly which bytes of the exe the build reads;
   their hash must match `layout/fingerprint.json`. Any other version or a damaged file stops here.
2. **Extract** the game's initialised data the code refers to (vtables, constant tables, strings, the thread-local
   template) into `.local/initdata/`. `layout/initdata/*.asm.tpl` hold the layout only: addresses, our symbol
   names, and which slots point where. Every place game bytes go is a fill directive (`@DB <address> <length>`)
   that is filled from your exe.
3. **Stage** (`.local/stage/`): directory junctions to skyre's `src/` and `include/`, this repository's `host/` and
   the extracted data, in the folder layout the build core expects. Nothing is copied, and the sources are never
   changed.
4. **Build** (`tools/core/build.py`) with Visual C++ 2017, toolset 14.16. It compiles every source file and the
   extracted data, then links.
   - **Code comes only from skyre.** The functions skyre has not written yet (`provenance` = `none` in
     `skyre/units/units.csv`) are ones nothing in the game uses, so the build leaves them out. Only data is read
     from your exe, never code.
   - **Build time:** the first build compiles about 68,000 files and links for a few minutes: 43 minutes on a 16-thread
     desktop that did other work at the same time (measured 2026-12-24). Later builds recompile only what changed.
   - **CPU use:** it compiles one file per CPU thread, at most 16 at once. `--jobs 4` limits it to four, which also needs
     less memory; `--low-priority` lets other programs go first.
   - **Bethesda.net** (the mods browser, the account login) is switched off in the build.
5. **Output**: `out/boot.exe` and its linker map, `out/boot.map`.

## The Steam executable

The build reads only the exe's data sections and its thread-local template, never its code, and it works directly on
the `SkyrimSE.exe` that Steam installs. Nothing in the exe needs to be changed or unpacked first.

Only the Steam exe of version 1.7.104 is supported for now. Step 1 refuses any exe whose data differs from it.

## What you need

- Windows 10 or 11.
- Visual C++ 2017, toolset 14.16: install the free
  [Visual Studio Build Tools](https://visualstudio.microsoft.com/downloads/) and select the individual component
  "MSVC v141 - VS 2017 C++ x64/x86 build tools (v14.16)". Tested with Build Tools 2022, which installs 14.16.27023.
  The build finds it through `vswhere`, or set `SKYRE_VCVARS` to its `vcvars64.bat`.
- [Git](https://git-scm.com/downloads/win).
- 64-bit [Python](https://www.python.org/downloads/windows/) 3.10 or newer.
- Your own copy of Skyrim Special Edition with `SkyrimSE.exe` 1.7.104.
- About 1.5 GB of free disk space (the two repositories 0.65 GB, the build 0.75 GB, exe and map 90 MB).

## Build it

```powershell
git clone --recurse-submodules https://github.com/skyre-project/skyre-exe.git
cd skyre-exe
python -I tools/skyre_build.py --exe "C:\path\to\Skyrim Special Edition\SkyrimSE.exe"
```

It prints little while it compiles; the details go to `.local/build_boot.log`. If you stop it, the next run goes on
where it was.

To update later: `git pull`, `git submodule update`, and the same build command.

To free the disk space again, run `python -I tools/skyre_build.py --clean`. Do not delete `.local/stage/` by hand: it
holds links to the source folders, and some tools would delete what they point to.

## Run it

Run `out/boot.exe` from your game folder, so it finds `Data\` the way the original exe does. Steps:

1. Copy `out/boot.exe` into the game folder next to `SkyrimSE.exe`.
2. Start it from there.

It never replaces or changes the original exe. Remove the copy when you are done.

Everything the build writes while it runs, crash reports included, goes to `boot_log.txt`
next to `boot.exe` (or to your temp folder if that one cannot be written). The run before is kept as
`boot_log.old.txt`. Started from a terminal, it writes to the terminal instead.

## Reporting differences and crashes

Anything the build does differently from the original game is a bug: report it in skyre's issues (see skyre's
[CONTRIBUTING.md](https://github.com/skyre-project/skyre/blob/main/CONTRIBUTING.md#reporting-a-difference)). The host has a crash reporter. It writes the
call stack as function addresses and names only, never bytes of your exe: attach that text, from `boot_log.txt`.

Never attach the built executable, crash dumps, game files, or anything from `.local/` or `out/`: the build copies
parts of the game into them, and a dump also holds whatever else was in memory, personal information included.

## Scoring functions against your exe

`tools/score.py` compares the functions of your build with the same functions of your exe, instruction by
instruction. It needs the disassembler [capstone](https://www.capstone-engine.org/): `pip install capstone`.

```
python tools/score.py --exe "C:\path\to\SkyrimSE.exe"                 # every function: totals by area, about 3 minutes
python tools/score.py --exe "C:\path\to\SkyrimSE.exe" --fn 140eec1a0   # one function: the original and ours, side by side
```

A second tool brings the numbers, the pictures and the table in skyre's README up to date from one run of the scorer:

```
python tools/progress.py --exe "C:\path\to\SkyrimSE.exe" --match-column
```

`tools/match_hashes.py` makes the hashes that skyre's `check.py --match` compares with. It has to run again only when
functions are added to `units/units.csv` or thread-local variables get new names.

Share the states and percentages freely, but what the tool
shows of the original's code is for you only: never put it into a commit, an issue or a pull request.

## Testing a rewrite against the original

When a rewritten function no longer compiles to the same instructions, `tools/emu.py` tests whether it still does the
same. It runs the original function from your exe and the one from the source in an emulator, on the same made-up
memory, and compares every call, the memory and the result. It needs `pip install unicorn capstone`.

```
python tools/emu.py --exe "C:\path\to\SkyrimSE.exe" 140eec1a0                 # your checkout against the original
python tools/emu.py --exe "C:\path\to\SkyrimSE.exe" 140eec1a0 --old main      # and the version of `main`
```

`EQUAL` is strong evidence, not a proof: read what it lists as not reached, and give it better test data with `--cfg`
(example: `tools/emu_examples/capsule.py`). The start of the file says what the method can't see.

## From a crash address to the function

```
python tools/where.py boot_log.txt      # every address in the log, with its function and source file
python tools/where.py 0xa75d60          # one address
```

The addresses belong to the build that crashed, so run it before you build again.

## Legal

See skyre's [LEGAL.md](https://github.com/skyre-project/skyre/blob/main/LEGAL.md); the same terms apply here. The host code (`host/`), the build tools
(`tools/`) and the layout files (`layout/`) are GPL-3.0-or-later.
