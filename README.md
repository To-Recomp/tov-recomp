# tov-recomp

to-recomp/tov-recomp

Static recompilation of Tales of Vesperia (Xbox 360 2008, PlayStation 3 2009, Definitive Edition 2019). One repository, per-platform targets: Xbox 360 (Xenon PowerPC), PS3 (Cell PPU/SPU), Switch (AArch64). The game is prepared once from your own dump, then runs without it. Known dumps and their status: `dumps.toml`. Per-release facts read by the tools: `config/releases.toml`. Per-platform findings and the order of work: `docs/platforms.md`; containers: `docs/svo.md`, `docs/data.md`; plain input: `docs/input.md`. Decisions: `docs/adr/`.

Status: the Xbox 360 Japan build is recompiled, compiled and runs on the host with a Xenos command processor and a Vulkan renderer, XMA audio and a pad. It plays the logos, the opening and the title, starts New Game and walks Zaphias's Lower Quarter; saving at a memory circle was checked. It runs on Linux and cross-builds for Windows. Only x360-jp has been run (Europe and the undub are configured, not built); not checked: anything past the first events (`docs/runtime.md`).

## Tools

- `tools/dump_identify.py dumps.toml <file-or-folder>...`: reads the header of an Xbox 360 or PS3 disc image, a `default.xex`, a PS3 package or the entry list of an NSP, hashes it and matches it against `dumps.toml`. Read-only, never decrypts. `python3 -m pytest tests`.
- `tools/xiso.py ls|extract|diff`: read-only XDVDFS lister and extractor for Xbox 360 images (data files only; nothing is decrypted).
- `tools/ps3iso.py ls|extract|diff`: the same for decrypted PS3 images; joins files stored as several extents.
- `tools/svo.py file.svo...`: lists the entries of a `.svo` (FPS4) archive; format notes in `docs/svo.md`.
- `tools/scel.py file.dat...`: lists the entry table of a `SCENARIO.DAT` (TO8SCEL), `--check` decompresses every payload; `tools/tss.py`: disassembles and checks the scripts inside; `tools/snd_tables.py`: reads the `.se3` banks, `StrConfig.stp` and the `.spb` index (`--check` on the `snd` directory); format notes in `docs/data.md`.
- `xenon/` and `tools/xenon_prepare.py`: the PowerPC front end (fork of XenonRecomp, no decryption code) and the driver that turns a plain PE into C++ outside the repository (`docs/xenon.md`).
- `runtime/`, `tools/gen_import_stubs.py`: the host runtime that runs the recompiled code (`docs/runtime.md`). The recompiled x360-jp build renders (Xenos command processor, shader translation, Vulkan), plays movies and sound and reaches the field.
- `tools/input_check.py <path>...`: says whether a file or folder is the plain input `prepare` accepts (`docs/input.md`), or what to supply instead.

Not affiliated with or endorsed by Bandai Namco Entertainment, Microsoft, Sony Interactive Entertainment, Nintendo or any game publisher or developer. This project contains no game files; you bring your own copy of the game.

## AI assistance

This project is developed with the help of AI coding assistants (large language models). A large part of the code, tests, documentation and issues is written by AI agents; the maintainer directs the work and reviews it. The result can still contain mistakes: check what matters to you before relying on it. Generated code is under the same licence as the rest of the repository.

License: GPL v3 (`LICENSE`). Contributions: `CONTRIBUTING.md`.
