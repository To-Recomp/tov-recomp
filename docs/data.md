# Data containers other than `.svo`

First bytes read with `tools/xiso.py` / `tools/ps3iso.py` on the owner's Japan and Europe Xbox 360 images and the PS3 ISO. Only magics and header words are recorded here; the internal layout of the formats marked "identified only" is not analysed (`#17`).

| File | Platform | Magic (first bytes) | What it is | Status |
| --- | --- | --- | --- | --- |
| `scenario.dat`, `language/scenario_*.dat`, `SCENARIO.DAT` | Xbox 360, PS3 | `TO8SCEL\0`, header size `0x20` | scenario container, big-endian; Europe has one per language. Entry table and payload compression read by `tools/scel.py` | table and compression read |
| `language/string_dic_*.so`, `STRING_DIC.SO` inside `string.svo` | Xbox 360 | `TSS\0`, header size `0x20` | appears at the start of every decompressed `scenario.dat` payload: a script (code, record table, string pool), see below | header measured |
| `movie/*.dat` | Xbox 360 | ASF header GUID `3026B275-8E66-CF11-A6D9-00AA0062CE6C` | Windows Media (ASF) video; identical first bytes on Japan and Europe | identified |
| `MOVIE/*.DAT` | PS3 | `BIKi` | Bink video | identified |
| `snd/MUSIC.spb` | Xbox 360 | `RIFF....WAVEXMA2` | XMA2 audio in a RIFF wave | identified |
| `snd/VO*.spb` | Xbox 360 | `RIFF....WAVEfmt ` | RIFF wave, format tag `0x0165` (XMA family) | identified |
| `snd/*.se3` | Xbox 360 | `SE3 ` | sound-effect bank; entry names `VB01_0101`...; `tools/snd_tables.py` | table read |
| `snd/StrConfig.stp` | Xbox 360 | `SPKD` | stream configuration, lists stream names (`MUSIC`, ...); `tools/snd_tables.py` | table read |
| `STREAM/*.NUB` | PS3 | not read | per-voice/music stream files (`MUSIC`, `VOBTL`, `VOCHT`, `VOSCE01..10`) | names only |
| `LIB_DATA/SYSPACK.DAT` | PS3 | `FPS4`, mask `0x8D` | FPS4 archive of 3 entries (`SYSTEX.TXM`, `SYSTEX.TXV`, `SYS_HSV_PARAM.DAT`); `tools/svo.py` lists it | parsed |
| `LIB_DATA/SHADER.DAT` | PS3 | `00000002 0004396C` | shader table, big-endian offsets | identified only |
| `D.DAT` | PS3 | ASCII | 13-byte text date, `2009/05/29` | trivial |
| `nxeart` | Xbox 360 | `PIRS` | STFS package (dashboard art) | identified |
| `$systemupdate/system.manifest` | Xbox 360 | `XMNP` | system update manifest | identified |

The game's sound set and video differ by platform (XMA and ASF on Xbox 360, Bink and `.NUB` streams on PS3), while the `.svo`, `SCENARIO.DAT` and string files keep the same container families. [INFERENCE: the game logic reads the same scenario and string formats on both platforms; unverified until an executable is analysed.]

## `TO8SCEL` table

Measured with `tools/scel.py` on `scenario.dat` (Japan, 1 445 entries), `language/scenario_us.dat` (Europe, 1 445) and PS3 `SCENARIO.DAT` (1 624). Big-endian.

- `0x00` magic, `0x08` file size, `0x0C` header size `0x20`, `0x10` entry count, `0x14` offset of the first payload (always `0x20 + count × 0x20`, the table end), `0x18` file size again in little-endian.
- Entry (`0x20` bytes): `u32 offset` (relative to the first payload), `u32 size`, `u32 size2` (decompressed size), five zero words. Every entry lies inside the file; offsets are not monotonic across the table. 106 of the 1 445 Japan entries are empty (size 0).
- Payload: `u8 1`, `u32 LE` compressed size (= `size - 9`), `u32 LE` decompressed size (= `size2`), then an LZSS stream: 4096-byte window, write position starting at `0xFEE`, window zero-filled, flag byte read least significant bit first, 1 = literal byte, 0 = two bytes `b0 b1` giving `offset = b0 | (b1 & 0xF0) << 4` and `length = (b1 & 0xF) + 3`. `python3 tools/scel.py --check scenario.dat` decompresses all 1 339 non-empty Japan payloads: sizes match the table and each result starts with `TSS\0`.

## `TSS` script (decompressed payload)

Big-endian header, measured over the 1 339 Japan payloads: `0x00 "TSS\0"`, `0x04` header size `0x20` (1 339 of 1 339), `0x08` a size inside the code, `0x0C` start of the record table (equals `0x20` + the word at `0x14`: 1 330 of 1 339; always inside the file), `0x14` code size, `0x18` a count, `0x1C` zero (1 303 of 1 339). The code is a stream of small big-endian records starting at `0x20`; after `0x0C` come fixed-size records and then a string pool of NUL-terminated strings (event names such as `VB99_9908`, `title`, `STOP MUSIC` in the sample read). The opcode set, the record layout and the meaning of the other header words are not established.

## `SE3` and `SPKD`

`tools/snd_tables.py` lists both. SE3 (108 Japan files, all fit): `"SE3 "`, `u32 LE` size of the ELBP block (= `8 + 0x30 × count`), `u32 BE 0x10`, `u32 BE 0x1800` (data block), `"ELBP"`, `u32 BE` count, then `count × 0x30` bytes of `char name[0x20]` plus zeros; the block at `0x1800` starts `00020100 00000000 00000020 <count>` followed by offsets and is not decoded. SPKD (`StrConfig.stp`, 299 152 bytes): header `"SPKD"`, `0xC`, 0, `0x20`, 0; 13 entries of `char name[16]`, `u32` count (1 for `MUSIC`, 4 for the voice streams), three section offsets into the file (`0xFFFFFFFF` = absent; the empty streams `VOSCE06`..`09` repeat one offset). The sections themselves are compressed and not decoded.

## Still unanalysed

The `TSS` opcode and record layout, the SE3 data block, the SPKD sections, and the `.spb` streams' index. They are tracked in #20 and need the executable's parsing code (the recompiled functions) or more samples.
