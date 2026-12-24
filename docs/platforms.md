# Platforms and findings

Inventory of the owner's library (`/mnt/library/games/Tales of/Vesperia/`), checked with `tools/dump_identify.py`. Hashes: `dumps.toml`.

| Release | Input | Verified against | CPU | Executable |
| --- | --- | --- | --- | --- |
| `x360-jp` | `.iso`, 7 835 492 352 B, XGD2 partition at `0xFD90000` | none | Xenon | `default.xex` 6 238 208 B, title `4E4D07E9`, media `16198D2F`, v4, entry `0x8237A718`, base `0x82000000` |
| `x360-eu` | `.iso` ×2 (Redump-style and scene `s-tov.iso`), 7 838 695 424 B | per download page, no report | Xenon | `default.xex` 6 238 208 B (identical in both), title `4E4D0805`, media `624415D4`, v2, entry `0x8237BB38` |
| `x360-us-undub` | folder of loose files + `default.xex` ×2 (plain and `DISPFIX`) | none | Xenon | title `4E4D07E9`, media `45A9E23A`, v1, entry `0x8237F018`; the two variants differ by 7 933 bytes |
| `ps3-jp` | `.iso` ×2, byte-identical, 8 854 437 888 B, volume `TOV_PS3` | none | Cell | `PS3_GAME/USRDIR/EBOOT.BIN` 9 267 776 B, `BLJS10053`, `VERSION 01.01`, `PS3_SYSTEM_VER 02.7600` |
| `ps3-jp-demo` | `.pkg`, 295 239 344 B | none | Cell | `NPJB90185`, encrypted |
| `ps3-jp-dlc` | 11 × `.pkg` (+ `.rap` licences, never read) | none | Cell | trial skill-set content, encrypted |
| `switch-us` | NSP base `v0`, update `v131072` (1.0.2), 2 DLC | none | AArch64 | NCAs, encrypted: not inspected |

Not in the library: the USA Xbox 360 retail disc, the Japanese/European Switch editions, PS4, Xbox One, Windows.

## Xbox 360

- All three `default.xex` carry `XEX2`, base `0x82000000`, the same size, the encrypted flag set and basic compression. Retail encryption is not removed by this project: the player supplies the decrypted, decompressed PE (`prepare` refuses a XEX as found on the disc).
- The three region executables differ in about 6.2 MB of 6.2 MB bytes (encryption diffuses every block); what actually differs between regions is only known after decryption. [INFERENCE: same code base, region-specific data and build; unverified.]
- Data layout, identical on the three: `*.svo` archives (`item`, `mg`, `string`, `ui`, `chara`, `btl`, `map`, `menu`, `ai`, `chat`, `common`, `effect`), `scenario.dat`, `snd/*.spb|*.se3|*.stp`, `movie/*.dat`. Measured with `tools/xiso.py diff`: the two Europe images list the same files and sizes. Against Japan:
  - Europe has `language/scenario_{us,uk,fr,de}.dat` and `language/string_dic_{us,uk,fr,de}.so` where Japan has a single `scenario.dat`.
  - Europe sound files are `US_`-prefixed (English voices; the game asks for them whenever `XGetGameRegion` is not 257 or 508, see docs/runtime.md); Japan's `snd/` holds the full music and event set (`MUSIC.spb`, `STC_*.se3`, `DYC_*.se3`).
  - The `*.svo` archives and `movie/*.dat` differ in size between the regions (region-specific data); Europe adds `$systemupdate/` and `nxeart`.

## PlayStation 3

- The two ISOs are byte-identical. Their sectors are decrypted (the ISO 9660 tree, `PARAM.SFO` and the `EBOOT.BIN` SELF header are readable); the SELF payload is still encrypted. The player supplies the decrypted ELF.
- Same `*.SVO` set as the Xbox 360 (`AI`, `BTL`, `CHARA` split in two extents, `CHAT`, `COMMON`, `EFFECT`, `ITEM`, `MAP`, `MENU`, `MG`, `NPC`, `SND`, `STRING`, `UI`) and `SCENARIO.DAT`, so one data-format tool serves both. The two ISOs list the same files and sizes (`tools/ps3iso.py diff`).

## Switch Definitive Edition

NSPs are PFS0 containers with a ticket, a certificate and NCAs (base 13.8 GB, update 1.0.2 323 MB, two 122 KB DLC stubs). Content is encrypted; this repository neither bundles nor calls decryption (`CONTEXT.md`). [INFERENCE: the Definitive Edition is a rebuild for 2019 hardware, not the Xbox 360/PS3 program; unverified.]

## Order of work

1. **Xbox 360** (`x360-jp`, `x360-eu`, `x360-us-undub`): PE load from the plain executable, PowerPC + VMX128 front end, kernel (`Xboxkrnl`/`Xam`) HLE, Xenos to host GPU, XMA audio, XDVDFS file access. Reference: Xenia.
2. **PS3** (`ps3-jp`): PPU ELF load, PRX imports (`cellSysutil`, `cellGcm`, ...), SPU programs, RSX. Reference: RPCS3.
3. **Switch**: after the others, on decrypted input only.

## Status

Identification done for every dump in the library (`tools/dump_identify.py`); data trees listed and compared with `tools/xiso.py`. No recompiler front end, no runtime, no `prepare` step. Nothing has been run on any release.
