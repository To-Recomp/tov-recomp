# xenon/: the PowerPC front end

`xenon/` is a fork of [hedge-dev/XenonRecomp](https://github.com/hedge-dev/XenonRecomp) (MIT, notice in `xenon/LICENSE-XenonRecomp.md`, taken at `ddd128b`). It converts the code of an Xbox 360 executable into C++ and is the only way this repository reads a game executable.

## What changed from upstream

- **No decryption, no decompression.** The XEX payload path, the XEX patcher, AES, SHA-1 and the LZX decoder are not in the tree (`tests/test_no_decryption_code.py` fails if they come back). The retail key constant was removed from `xex.h`. Collection rule, see `CONTEXT.md`.
- **Plain PE input.** `Image::LoadPlainImage` takes the player's decrypted basefile (`docs/input.md`) plus the unmodified `default.xex`, of which only the unencrypted header is read: load address, entry point, import libraries (thunks are named from the kernel and XAM export tables).
- **Config keys** `pe_path` and `xex_header_path` replace `file_path`, `patch_file_path` and `patched_file_path`. Title updates (`.xexp` patches) are not supported.
- **Instructions added** that upstream did not translate and Vesperia uses: `eqv`, `lhbrx`, `mulhd`, `cror`, `crorc`, `vslh`, `vsrh`, `vsrah`, `vsrab`, `vrlh`, `vspltish`, `vsubshs`, `vsububm`, `vaddsbs`, `vaddsws`, `vmaxsh`, `vminsh`, `vavguh`, `vcmpequh`, `vcmpgtsh`, `vcmpgtsw`, `vpkswss`, `vpkswus`, `vpkshss`, `vpkuhus` (and their 128 forms), `vsel128`, `vcfpuxws128`; the record form of `vcmpgtuh` now sets CR6. Still unimplemented: `macchwu`, `maclhwu` (3 sites in the JP build).
- The switch-table error names the enclosing function (`tools/xenon_bounds.py` reads it).
- The binutils PowerPC disassembler in `xenon/thirdparty/disasm` is GPL licensed, compatible with this repository.

## Build

```
cmake -S xenon -B /var/tmp/tov-build/xenon -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build /var/tmp/tov-build/xenon -j4
```

Dependencies (fmt, toml++, xxHash, simde) are fetched at configure time.

## Use

```
tools/xenon_prepare.py x360-jp /var/tmp/tov-input/x360-jp /var/tmp/tov-work/x360-jp /var/tmp/tov-build/xenon
```

checks the input, runs XenonAnalyse (jump tables), runs XenonRecomp and extends function bounds until no switch case leaves its function. The generated C++ goes into `<work>/ppc/` and is never committed (collection rule: nothing derived from a game is distributed).

## Measured on `x360-jp`

| Fact | Value |
| --- | --- |
| Image | base `0x82000000`, size `0xF40000`, code `0x820B0000`+`0x4790C4` |
| Jump tables found by XenonAnalyse | 459 |
| Functions (recompiler) | 52 836 |
| Explicit function bounds needed | 51 (`config/x360-jp.toml`, found by `xenon_bounds.py` in 3 passes) |
| Generated sources | 109 files, about 82 MB |
| Save/restore helpers | all eight found by byte pattern; `setjmp`/`longjmp` not yet located |
