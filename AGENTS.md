# AGENTS.md

Instructions for AI coding agents working in this repository. The rules of the source code itself are in skyre's
[AGENTS.md](https://github.com/skyre-project/skyre/blob/main/AGENTS.md); this file covers the builder.

## What this repository is

Tools that build a working `SkyrimSE.exe` 1.7.104 from skyre's source and the user's own copy of the game:
`tools/extract.py` checks the exe and fills the data templates, `tools/skyre_build.py` stages and builds, `host/`
is the small program around the game code (startup, crash reporter). `skyre/` is a submodule.

## Never

- **Never commit anything from `.local/` or `out/`**, or any other file made from the user's exe: extracted data,
  objects, the built exe, maps, logs, dumps. Both folders are git-ignored; keep it that way.
- **Never put bytes of the game into a tracked file.** `layout/initdata/*.asm.tpl` hold the layout only: addresses,
  symbol names, and fill directives (`@DB <address> <length>`) for every place game bytes go. A template that holds
  game bytes, or a tool that writes them into a tracked file, is a bug.
- **Never change `layout/fingerprint.json` to make an exe pass** without showing that its data really is identical
  where the templates read it. The fingerprint is what keeps a build from mixing our layout with another version's
  data.
- **Never edit skyre's source from here.** Changes to the game code go to skyre as their own pull request; this
  repository only moves its `skyre/` submodule to a commit of skyre's `main`.
- **Never delete `.local/stage/` recursively.** It holds directory junctions into the source checkout; a recursive
  delete can follow them and delete the sources. Remove the junctions with `rmdir`, or let the build recreate them.

## Every change

1. **Build from a clean clone** before opening a pull request that changes `tools/`, `layout/` or `host/`:
   `python -I tools/skyre_build.py --exe <path to SkyrimSE.exe>` must finish and produce `out/boot.exe`.
2. **Run the result** when the change affects what the exe does (host, entry, layout): start `out/boot.exe` from a
   game folder and reach the main menu. Say in the pull request how far it was tested.
3. **Say how the change was made**: which model or tool did most of the work. The person who opens the pull request
   is responsible for it.

## Writing style

- Host code is C++ built with the same toolset as skyre (Visual C++ 2017, 14.16). Keep it small: it exists to start
  the game code and report crashes, not to change the game. Code comes only from skyre; only data is read from the
  user's exe.
- Python tools use the standard library only and run with `python -I`. The exceptions are `tools/score.py`
  (capstone) and `tools/emu.py` (capstone and unicorn).
- Comments say what the code does and why, in plain words.
