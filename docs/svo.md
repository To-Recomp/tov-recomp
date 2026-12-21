# `.svo` containers

Measured with `tools/svo.py` on the owner's Xbox 360 (Japan, Europe) and PS3 (Japan) dumps. Nothing here is copied from game data; names listed are examples of what the tool prints.

A `.svo` is an **FPS4** archive, big-endian on Xbox 360 and PS3 (the parser also accepts little-endian for later ports).

| Offset | Field |
| --- | --- |
| `0x00` | `"FPS4"` |
| `0x04` | entry count (includes the terminator) |
| `0x08` | header size, always `0x1C` |
| `0x0C` | data alignment (`0x800` in the owner's files; the first file starts at the next multiple after the table) |
| `0x10` | u16 entry size `0x2C`, u16 field mask `0x0F` |
| `0x14` | `0x00010000`, meaning unknown |
| `0x18` | end of the entry table |

Entry (`0x2C` bytes): `u32 offset`, `u32 padded size`, `u32 size`, `char name[32]` (field mask `0x0F`). Other masks list the fields in mask-bit order (`0x1` offset, `0x2` padded size, `0x4` size, `0x8` name, any other bit one unknown `u32`); `LIB_DATA/SYSPACK.DAT` on PS3 uses mask `0x8D` (offset, size, name, one unknown word). The last entry has an empty name and zero sizes; its offset is the end of the archive and equals the file size.

## Findings

- All 12 Xbox 360 archives per region parse and every entry lies inside its file: `ai, btl, chara, chat, common, cook, effect, item, map, menu, mg, string`, plus `UI` (Japan and Europe). Entry counts are the same on Japan and Europe for `ai` (235), `item`, `menu`, `mg`, `cook`, `effect` (2770); they differ for `btl`, `chara`, `chat`, `common`, `map`, `string`, `UI`.
- Europe adds per-language entries: `BTL_PACK_{DE,FR,UK,US}.DAT`, `VC*{DE,FR,UK}.DAT` in `chat`, `COMALLDE.*` in `UI`, a `REGION` entry in `common`, a `DUMMY.SO` in `string`. Japan has `BTL_PACK.DAT` and `VC*J.DAT`/`VC*US.DAT`.
- PS3 `.SVO` use the same format. `MENU.SVO` carries 7 entries (Xbox 360: 4: `COOKDATA.BIN` moves from `cook.svo` into it), `BTL.SVO` 3 (adds `BTL_EFFECT.DAV`), `COMMON.SVO` 10 (Xbox 360: 3 or 4), and there is an `NPC.SVO` with no Xbox 360 counterpart. [INFERENCE: PS3 repackaged the same data set with more per-version files; unverified beyond the names.]
- **PS3 split files**: `CHARA.SVO` and `MAP.SVO` exceed the 1 GiB single-file extent of the ISO and appear as two ISO 9660 extents of the same name (`1 073 739 776 B` plus a continuation). The first extent starts with the FPS4 header, the second is raw continuation: the end offset of the table equals the sum of both. `tools/ps3iso.py` joins them (`CHARA.SVO` 1 934 553 088 B, `MAP.SVO` 1 443 745 792 B).
- Entry tables of the large archives are big: `chara` 3 300 entries on Japan, `UI` 3 805 on PS3. `tools/svo.py` reads the table from the file, so no fixed size limit applies.

## Tool

`tools/svo.py file.svo...` lists entries and exits 1 when an entry runs past the end of the file or the header is not FPS4. It does not extract.
