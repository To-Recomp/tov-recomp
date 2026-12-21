# 0001: one repository, one program per port, plain input only

Status: accepted (M0)

## Context

The owner's library holds Tales of Vesperia on Xbox 360 (Japan/Korea, USA undub folder, Europe), PlayStation 3 (Japan, Japan Asia, a demo, eleven DLC), and Switch (Definitive Edition base, update 1.0.2, two DLC). The collection forbids decryption code and keys.

Inputs found (`docs/platforms.md`): the Xbox 360 `default.xex` is encrypted and basic-compressed on every release; the PS3 ISOs are already decrypted at image level but the `EBOOT.BIN` SELF inside is still encrypted; the Switch NSPs hold encrypted NCAs.

## Decision

1. One game repository, `tov-recomp`, one `[[release]]` per port and region in `dumps.toml`. Game-agnostic pieces come from `common` and `overlay`; front ends are separate per CPU (PowerPC Xenon with VMX128, Cell PPU and SPU, AArch64). Per-game facts (entry points, hooks) live in config files here.
2. Input is plain only. Xbox 360: decrypted, decompressed PE of `default.xex`. PS3: decrypted ELF. Switch: extracted `exefs`/`romfs`. Players produce them with third-party tools on their own machine. An encrypted input is refused with a message naming what to supply.
3. Release order: Xbox 360 first (original data layout, smallest executable at 6.2 MB, three regions plus the undub), then PS3 (same data layout, adds Cell SPU work), then the Definitive Edition, which is a rebuild of the game and gets its own analysis. Each ships on its own once green; the catalog entry flips per platform.

## Consequences

- No ISO or NSP is ever rewritten or decrypted by this repository; `tools/dump_identify.py` only reads headers.
- The Xbox 360 and PS3 programs read the same `*.SVO` data, so the data-format tooling is shared between them.
- The Definitive Edition stays at identification until plain input exists and the runtime question (AArch64 translation versus an engine port) is analysed.
