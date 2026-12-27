# Data containers other than `.svo`

First bytes read with `tools/xiso.py` / `tools/ps3iso.py` on the owner's Japan and Europe Xbox 360 images and the PS3 ISO. The internal layout of the formats marked "identified only" is not analysed (`#17`); the others were read from the parsing code of the Japan executable (`#20`, guest addresses `sub_XXXXXXXX` below, from the recompiled C++ of `default.xex`) and checked against every file of the Japan disc. The Europe and PS3 files were not re-checked.

| File | Platform | Magic (first bytes) | What it is | Status |
| --- | --- | --- | --- | --- |
| `scenario.dat`, `language/scenario_*.dat`, `SCENARIO.DAT` | Xbox 360, PS3 | `TO8SCEL\0`, header size `0x20` | scenario container, big-endian; Europe has one per language. Entry table and payload compression read by `tools/scel.py` | table and compression read, checked |
| `language/string_dic_*.so`, `STRING_DIC.SO` inside `string.svo` | Xbox 360 | `TSS\0`, header size `0x20` | appears at the start of every decompressed `scenario.dat` payload: a script for the executable's stack machine (code, data segment), `tools/tss.py` | header and instruction set read, checked |
| `movie/*.dat` | Xbox 360 | ASF header GUID `3026B275-8E66-CF11-A6D9-00AA0062CE6C` | Windows Media (ASF) video; identical first bytes on Japan and Europe | identified |
| `MOVIE/*.DAT` | PS3 | `BIKi` | Bink video | identified |
| `snd/MUSIC.spb` | Xbox 360 | `RIFF....WAVEXMA2` | 94 XMA2 waves in RIFF containers, each at a 2048-byte multiple; index in `StrConfig.stp` | index read, checked |
| `snd/VO*.spb` | Xbox 360 | `RIFF....WAVEfmt ` | RIFF waves, format tag `0x0165` (XMA family), same layout; `VOSCE06`..`09` are empty files | index read, checked |
| `snd/*.se3` | Xbox 360 | `SE3 ` | sound-effect bank: names, tone table, XMA waves; `tools/snd_tables.py` | read, checked |
| `snd/StrConfig.stp` | Xbox 360 | `SPKD` | stream configuration: for each `.spb` its wave index, names and a parameter table; `tools/snd_tables.py` | read, checked (parameter table meaning unknown) |
| `STREAM/*.NUB` | PS3 | not read | per-voice/music stream files (`MUSIC`, `VOBTL`, `VOCHT`, `VOSCE01..10`) | names only |
| `LIB_DATA/SYSPACK.DAT` | PS3 | `FPS4`, mask `0x8D` | FPS4 archive of 3 entries (`SYSTEX.TXM`, `SYSTEX.TXV`, `SYS_HSV_PARAM.DAT`); `tools/svo.py` lists it | parsed |
| `LIB_DATA/SHADER.DAT` | PS3 | `00000002 0004396C` | shader table, big-endian offsets | identified only |
| `D.DAT` | PS3 | ASCII | 13-byte text date, `2009/05/29` | trivial |
| `nxeart` | Xbox 360 | `PIRS` | STFS package (dashboard art) | identified |
| `$systemupdate/system.manifest` | Xbox 360 | `XMNP` | system update manifest | identified |

The game's sound set and video differ by platform (XMA and ASF on Xbox 360, Bink and `.NUB` streams on PS3), while the `.svo`, `SCENARIO.DAT` and string files keep the same container families. [INFERENCE: the game logic reads the same scenario and string formats on both platforms; unverified until an executable is analysed.]

## Compressed blocks

The executable's generic block routine (`sub_820D5528` returns the decompressed size, `sub_820D5570` decompresses) reads `u8 kind`, `u32 LE` compressed size, `u32 LE` decompressed size, then the data. It handles `kind` 0 (stored: the data is copied), 1 (`sub_820D51C0`), 3 (`sub_820D5348`), and a first word `0x0FF512EE` (an XMemCompress stream decoded through kernel calls, never seen on the Japan disc; `tools/scel.py` refuses it). Any other `kind` is an error (`-1`). Scenario payloads and the sections of `StrConfig.stp` are such blocks. `tools/scel.py` decompresses all three kinds (`scel.decompress`).

Both LZSS kinds are Okumura's: 4096-byte ring, flag byte read least significant bit first, 1 = literal, 0 = two bytes `b0 b1` giving `v = b0 | (b1 & 0xF0) << 4` and a copy of `(b1 & 0xF) + 3` bytes from ring position `v`; every output byte is written to the ring as it is produced (a match may read what it has just written). The ring is not zero-filled: bytes 0..2047 are `(i, 0, i, 0, i, 0, i, 0)` for `i = 0..255`, bytes 2048..3839 are `(i, 255, i, 255, i, 255, i)`, the rest is zero. The write position starts at 4078 (kind 1) or 4079 (kind 3). Kind 3 adds a run: when the length nibble is `0xF`, `v < 256` means a run of `v + 19` copies of the next input byte, otherwise a run of `(v >> 8) + 3` copies of `b0`. The loop stops when the compressed size is used up. (The first notes here assumed a zero-filled ring and no overlap; that gave the right sizes and a wrong content. Scripts decompressed that way decoded to nonsense.)

## `TO8SCEL` table

Measured with `tools/scel.py` on `scenario.dat` (Japan, 1 445 entries), `language/scenario_us.dat` (Europe, 1 445) and PS3 `SCENARIO.DAT` (1 624). Big-endian.

- `0x00` magic, `0x08` file size, `0x0C` header size `0x20`, `0x10` entry count, `0x14` offset of the first payload (always `0x20 + count × 0x20`, the table end), `0x18` file size again in little-endian.
- Entry (`0x20` bytes): `u32 offset` (relative to the first payload), `u32 size`, `u32 size2` (decompressed size), five zero words. Every entry lies inside the file; offsets are not monotonic across the table. 106 of the 1 445 Japan entries are empty (size 0).
- Payload: a compressed block (above), `size` = compressed size + 9, `size2` = decompressed size. The scenario loader is `sub_822AA3F8`: it reads the entry (`offset` + the word at header `0x14`), asks `sub_820D5528` for the size and decompresses with `sub_820D5570`.

Proof: `python3 tools/scel.py --check /var/tmp/tov-data/x360-jp/scenario.dat` (about 30 s): 1 339 payloads decompressed, 106 empty, 0 problems. It fails if a size differs from the table, a payload is not kind 1, or the result does not start with `TSS\0`.

## `TSS` script

A decompressed payload is a program for a stack virtual machine in the executable. The same machine, `sub_820D0BD8` (create), `sub_820D0A40` (load a script), `sub_820CF440` (run one thread until it yields), `sub_820D09B0` (run every live thread once), runs other script types too; the scenario one is created by `sub_822AA3F8` with 64 threads and the host function dispatcher `sub_822A94F8`. `python3 tools/tss.py --dis scenario.dat N [--data]` lists script `N`.

**Header** (big-endian words; what `sub_820D0A40` does with them): `0x00 "TSS\0"`; `0x04` code offset (VM code base = script + this; `0x20` always); `0x08` entry pc of thread 0, a byte offset from the code base (`0xFFFFFFFF` on the two 64-byte scripts without code); `0x0C` data segment offset (VM data base; the segment runs to the end of the script); `0x10` start pc of threads the host starts with `sub_820D0718` (`0xFFFFFFFF` on 978 scripts, otherwise a pc at an opcode-`0x11` word); `0x14` code size (`= 0x0C word - 0x20`); `0x18` data segment size (`= script size - 0x0C word`); `0x1C` always `0x800` (copied to the VM, no reader found: a thread's stack pointer starts at the constant `0x800`). The data segment holds NUL-terminated strings (`STOP MUSIC`, event and map names) and initial values, addressed by byte offsets from the instructions. The earlier note about "fixed-size records" was wrong.

**Machine.** A thread has a pc (byte offset in the code), a data stack of 2048 bytes (stack pointer starts at `0x800`, pushes subtract 4), a frame pointer, and 256 value entries of 12 bytes (`u32` value, `u32` address of the variable it came from, `u16` type, `u16` aux) with a count `n`. Thread frames are 3108 bytes (`12 × 259`): entries, then `n` at `+3072`, pc `+3084`, stack pointer `+3088`, frame pointer `+3092`, flags `+3096`, wait counter `+3100`, wait pointer `+3104`, stack buffer pointer `+3076`/`+3080`.

**Instructions** are 32-bit words `op:8 b1:8 imm16:16`, fetched at the pc, which then moves on by 4; a "next word" is fetched the same way. Opcode 0 and every value above 20 do nothing. Handlers are in `sub_820CF440` (table of 20 words at `0x820CF560`).

| op | name | words | effect |
| --- | --- | --- | --- |
| 1 | alu | 1 (2 if `b1` is 42 or 43) | `sub_820CD4A8`, `b1` = sub-opcode 0..44 (45-way switch). 0 = drop the top entry (`n -= 1`, by far the commonest). Sub-opcodes seen on disc: 0..13, 15..17, 20..34, 36, 38..44; the others are not decoded one by one |
| 2 | push | 1 or 2 | pushes an entry, `type = op << 8 \| b1`. `b1 & 0x80`: value = data base + next word. Otherwise by `b1`: 2 = `imm16 & 0xFF`, 3 = signed 8 bit, 4 = `imm16`, 5 = signed 16 bit (no more words); 1, 6, 7, 8 = the next word (kind 8 carries float bit patterns such as `0x42C80000`: [INFERENCE] that it is the float kind); other `b1` = `imm16` |
| 3, 4 | ldl, ldd | 2 | push a variable entry; next word is the offset: op 3 = frame pointer − word, op 4 = data base + word; `b1` = type/flags, value loaded by `sub_820CC618` |
| 5 | call | 2 | next word `0xFFFFFFFF`: host function `imm16` with `b1` arguments taken from the data stack (first pushed = first argument). `imm16` `0xFFFF`/`0xFFFE` are print-style helpers (`sub_820CC8D0`, `sub_820CCCD0`), `0xFFFD` = wait `arg0` scheduler ticks (flag 4, counter at `+3100`; 16 597 uses on disc), `0xFFFC` = wait until the word at address `arg0` is 0 (flag 8; never on disc), anything else goes to the host callback (VM word 0); the result becomes a new entry (type `0x207`). Any other next word: script call to that pc (return pc and frame pointer pushed; on disc `imm16` is `0xFFFF` on 74 335 of the 78 896 script calls reached from the entry points) |
| 6 | ret | 1 | stack pointer = frame pointer, pop frame pointer, pop pc |
| 7 | end | 1 | thread 0: the run returns 1 (script finished); other threads: freed |
| 8, 9, 10 | jmp, jz, jnz | 2 | pc = next word; 9/10 test the value of the entry last dropped by `alu 0` |
| 11, 12, 13 | jmpr, jzr, jnzr | 1 | the same with `pc += signed imm16`; never used on the Japan disc |
| 14 | arg | 1 | push the last dropped entry on the data stack; `imm16 != 0` converts it first (`sub_820CD368`), 2/3 keep 8 bits, 4/5 16 bits |
| 15 | popr | 1 | pop the data stack into the last dropped entry; never used on disc |
| 16, 17 | spadd, spsub | 2 | stack pointer ± next word (drop call arguments / reserve locals) |
| 18 | nop | 1 | never used on disc |
| 19 | spawn | 2 | start a thread at the next word with `b1` arguments; its return pc is the sentinel `0xDEADBEAF` (6 scripts jump to it) |
| 20 | retype | 1 | the entry a call just pushed gets type `0x200 \| b1`, aux `imm16` |

A call looks like: `push args; alu 0 (drop); arg; ...; call; retype; spadd 4×argc`. Host function ids index a table of guest function pointers at `0x82016388` (ids 1..812; the Japan scripts use 377 distinct ids up to 789, all present in the table).

Proof: `python3 tools/tss.py --check /var/tmp/tov-data/x360-jp/scenario.dat` (about 30 s): 1 339 scripts, 10 273 316 instructions reached from the entry points, 623 495 host calls, 93 156 script calls, 6 jumps to the sentinel, 0 problems. It fails if a header word breaks the rules above, an instruction would run past the code, a jump or script-call target is outside the code or not word-aligned, or an instruction starts inside another one. Opcodes seen on disc: 1, 2, 3, 4, 5, 6, 7, 8, 9, 14, 16, 17, 19, 20 (never 10 to 13, 15, 18). Each of the 651 778 calls reached from the entry points is immediately followed by a `retype`.

## `SE3` sound banks

`python3 tools/snd_tables.py file.se3` lists a bank. Layout (`sub_823397A0` opens it, `sub_820D9138` reads the names, `sub_823DA9C8` registers the "nuSound2" bank, getters `sub_823DB0D8`..`sub_823DB538`): `"SE3 "`, `u32 LE` size of the name block, `u32 BE` name block offset (`0x10`), `u32 BE` bank header offset (varies: `0x800`, `0x1800`, `0x3800`, ...; the earlier note of a fixed `0x1800` was wrong). Name block: `"ELBP"` (a stream bank uses `"SLBP"`), `u32 BE` count, `count × 0x30` bytes, each a NUL-terminated name (33 characters at most on disc, so not `char[0x20]`). Bank header: `u8` endian flag 0 (big), `u8 2`, `u8 1`, `u8 0` (the engine refuses other versions and little-endian banks), `u32 0`, `u32` bank id, `u32` tone count (= name count), `u32` header size, `u32` body size, `u32 0x20` (offset of the tone offset table), `u32` offset of the first tone (the table end rounded up to 16). The file is name block, zero padding up to the header offset, the header (header size bytes, a multiple of 2048), the body (body size bytes: the waves). The tone offset table is `count × u32` offsets from the start of the bank header, ascending. A tone, stride `0xE0` (32-byte format) or `0xF0` (44-byte format), reads: `+0x00` `"xma\0"`, `+0x14` wave size, `+0x18` wave offset in the body, `+0x1C` format size, `+0x30..+0xBB` voice attributes (volume, pitch, 3D parameters, envelope: not decoded, accessor `sub_823DB370`), `+0xBC` the format chunk handed to the XMA voice: size 32 with tag `0x0165`, or size 44 with tag `0x0401`. Wave sizes and offsets are multiples of 2048 (the engine rejects other play buffers); the wave of tone `i` is at body + offset. Name `i` belongs to tone `i`: `sub_820DC578` stores each name in a 97-bucket table keyed by `h = h × 137 + char` (signed chars, 32-bit) `% 97` (the hash is computed at run time, nothing on disc to check).

## `StrConfig.stp` (SPKD) and the `.spb` streams

`python3 tools/snd_tables.py StrConfig.stp` lists the table. `"SPKD"`, `u32 BE` entry count (12), `u32 0`, `u32` offset of the entry table (`0x20`), `u32 0`. Entry (`0x20` bytes, `sub_82339CF8`/`sub_82339E28`): `char name[16]`, `u32` 4 (1 for `MUSIC`; the engine does not read it in `sub_823399B8`), offsets of sections A, B, C (`0xFFFFFFFF` = none, only C of `MUSIC`). Each section is a compressed block (above; kinds 1 and 3 on disc, kind 0 for the shared empty block), decompressed by `sub_823399B8` when a stream is opened:

- **A, stream index** (`sub_823DEC10`/`sub_823DEC50`: count at `+4`, entry `i` at `+16+4i`, value `<< 11` = byte offset): `u32` size of A in 2048-byte units (A is padded to that), `u32` wave count, `u32` size of the `.spb` in 2048-byte units, `u32 0`, then the start of each RIFF wave in 2048-byte units (the first is 0).
- **B, names**: `"SLBP"`, `u32` count, `count × 0x30` NUL-terminated names (`MUS_T01_CAP`, `VB01_0101`, `VS01_001`), same layout as the `SE3` name block.
- **C, `iPck`** (`sub_820DC9F0`): `"iPck"`, `u32` count (= wave count), `u32 0x10`, `u32 0x10 + 4 × count`, `count × u32` (offset into the record area, or `0xFFFFFFFF`), then 16-byte records (bit-mask-like bytes, `00 0F 00 05 2F ...`). Meaning of the records unknown.
- `VOSCE06`..`VOSCE09` (empty `.spb`) point A, B and C at one stored, empty `iPck` block.

A `.spb` file is the waves back to back, each a RIFF (`WAVEXMA2` for `MUSIC`, `WAVEfmt ` with tag `0x0165` for the voices) starting at a multiple of 2048 and ending before the next one.

Proof: `python3 tools/snd_tables.py --check /var/tmp/tov-data/x360-jp/snd` (instant): 108 SE3 banks, 12 streams, 0 problems. For the banks it checks every rule above (names, header, tone table order and bounds, wave alignment, format tags, file size = name block + header + body). For the streams it checks the entries, every section decompresses to its stated size, A/B/C counts agree, A's total equals the `.spb` size, and each of the 13 725 waves starts with `RIFF` and fits before the next.

## Still unknown

Each item names the function to start from.

- `alu` sub-opcodes (`sub_820CD4A8`, table of 45 handlers; helpers `sub_820CD280`, `sub_820CD300`, `sub_820CD368`, `sub_820CC618`, `sub_820CC710`, `sub_820CC880`): which sub-opcode is add, compare, assign. By instruction mix (`add`, `mullw`, `divwu`, `fcmpu`, `and`, `or`, `xor`, `slw`, `srw`) 10..19 look like arithmetic and bit operations and 20..25 like comparisons: [INFERENCE]. Sub-opcodes 42 and 43 read a word, purpose unknown. Opcode 2 kind meanings (integer/float tags) and the type words `0x207`, `0x201` are not decoded.
- What each host function does: ids 1..812 in the table at `0x82016388`; the dispatcher is `sub_822A94F8`. Special ids `0xFFFC`..`0xFFFF` are in `sub_820CF440` / `sub_820CC8D0` / `sub_820CCCD0`.
- TSS header `+0x1C` and `+0x18` uses beyond the checks (`sub_820CF440`, ops 3/4 compare a value with VM word 24); how the scenario code picks a script and starts `+0x10`'s function.
- The `iPck` records of `StrConfig.stp` (parser `sub_820DC9F0`, stream objects built in `sub_820D8D90`), the `u32` after each stream name, and where the stream thread (`sub_823E10D8`) reads index A.
- `SE3` voice attributes at tone `+0x30..+0xBB` (`sub_823DB370`, `sub_823DA9C8` copies them into the voice table) and the bank id use.
- `snd/config.bin`, `config_3d.bin` (`CnuSound2Config::SetBinData`, `sub_823DF3F0`), the Europe and PS3 variants of all of the above.
