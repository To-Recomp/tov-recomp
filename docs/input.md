# Plain input

`prepare` accepts only decrypted input. This repository neither bundles nor calls decryption code, and holds no keys (collection rule, `CONTEXT.md`). You make the plain input on your own machine, from your own copy, with third-party tools.

`tools/input_check.py <path>...` says whether a file or folder is accepted and, if not, what to supply. It is read-only.

| Platform | You have | `prepare` needs | Checked as |
| --- | --- | --- | --- |
| Xbox 360 | `default.xex` on the disc or in the undub folder (XEX2, encrypted, basic-compressed) | the decrypted, decompressed PE of that XEX, PowerPC big-endian, image base `0x82000000` | `input_check.py` |
| PS3 | ISO with decrypted sectors, `EBOOT.BIN` (SELF with encrypted payload) | the decrypted ELF of `PS3_GAME/USRDIR/EBOOT.BIN` (ELF64, big-endian, PowerPC64), plus the `PS3_GAME` data | `input_check.py` |
| Switch | NSP (PFS0 of encrypted NCAs) | a folder with `exefs/main` (NSO0) and `romfs/` extracted from the base and update | `input_check.py` on the folder |

How to produce them, with tools that exist outside this project (their documentation, not this repository, is the reference):

- **XEX**: XexTool v6.3 by xorloser (`xextool.exe`, a Windows program; it runs under Wine). `xextool -l default.xex` prints the header; `xextool -b default.pe default.xex` writes the basefile, a plain PE (`MZ`, PowerPC, image base `0x82000000`, size equal to the XEX image size). The Vesperia XEX files are encrypted but not LZX-compressed (the "basic" compression flag means uncompressed). Run it on a copy outside this repository; the tool and its output never enter a To-Recomp repository.
- **SELF**: an emulator or a PS3 SELF tool that decrypts the executable of a game you own into an ELF (RPCS3 documents its own handling).
- **NSP**: a Switch container tool that extracts a title you dumped from your own console, with your own keys, into `exefs` and `romfs`.

The data files (`*.svo`, `SCENARIO.DAT`, sound, movies) are not encrypted on Xbox 360 and PS3 discs and are read directly with `tools/xiso.py` and `tools/svo.py`.

Regional builds each need their own executable: the Japan, Europe and undub `default.xex` differ (`dumps.toml`).
