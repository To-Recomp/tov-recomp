# 0003: PowerPC front end is a fork of XenonRecomp with the XEX decryption removed

Status: accepted (M1). The owner instructed "proceed, respecting repository licences" on 2026-12-21.

## Context

The Xbox 360 program needs a recompiler for PowerPC with VMX128. Three options were weighed in #8: (a) use hedge-dev/XenonRecomp outside the repositories as a third-party tool; (b) fork it and strip the XEX loader so it takes a plain PE; (c) write a front end from scratch on the ps2recomp decoder structure.

XenonRecomp (MIT) already handles jump tables (XenonAnalyse), save/restore helpers and function bounds through a per-game TOML, and covers VMX128. It ships no runtime. Its XEX loader decrypts and decompresses the executable (AES, LZX), which the collection forbids in any To-Recomp repository (ADR 0001).

## Decision

Option (b). `xenon/` is a fork taken at upstream `ddd128b` (MIT notice kept in `xenon/LICENSE-XenonRecomp.md`):

1. The XEX payload path, patcher, AES, SHA-1 and LZX are removed; the retail key constant is gone. `tests/test_no_decryption_code.py` fails if they return.
2. Input is the player's decrypted, decompressed PE plus the unmodified `default.xex`, from which only the unencrypted header is read (load address, entry, imports). Config keys `pe_path` and `xex_header_path` replace upstream's file keys; `.xexp` title updates are unsupported.
3. Instructions Vesperia uses that upstream did not translate are added in the fork; `macchwu` and `maclhwu` are not translated; no build we generate uses them.
4. Per-game facts (save/rest helpers, jump tables, explicit function bounds) live in `config/x360-jp.toml`, produced by `tools/xenon_prepare.py` and `tools/xenon_bounds.py`. The generated C++ is built outside the repository and never committed.

## Consequences

- Kernel, XAM, GPU, XMA, XDVDFS and file layer are our own runtime (`runtime/`, ADR 0002).
- Upstream improvements must be merged by hand, keeping the stripped loader.
- The bundled binutils PowerPC disassembler is GPL-licensed, compatible with this GPL v3 repository.
- Result for `x360-jp`: 459 jump tables, 52 836 functions, 51 explicit bounds (`docs/xenon.md`); the generated code runs the game.
