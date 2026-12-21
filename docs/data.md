# Data containers other than `.svo`

First bytes read with `tools/xiso.py` / `tools/ps3iso.py` on the owner's Japan and Europe Xbox 360 images and the PS3 ISO. Only magics and header words are recorded here; the internal layout of the formats marked "identified only" is not analysed (`#17`).

| File | Platform | Magic (first bytes) | What it is | Status |
| --- | --- | --- | --- | --- |
| `scenario.dat`, `language/scenario_*.dat`, `SCENARIO.DAT` | Xbox 360, PS3 | `TO8SCEL\0`, header size `0x20` | scenario/event script container, big-endian; Europe has one per language | identified only |
| `language/string_dic_*.so`, `STRING_DIC.SO` inside `string.svo` | Xbox 360 | `TSS\0`, header size `0x20` | string dictionary, big-endian | identified only |
| `movie/*.dat` | Xbox 360 | ASF header GUID `3026B275-8E66-CF11-A6D9-00AA0062CE6C` | Windows Media (ASF) video; identical first bytes on Japan and Europe | identified |
| `MOVIE/*.DAT` | PS3 | `BIKi` | Bink video | identified |
| `snd/MUSIC.spb` | Xbox 360 | `RIFF....WAVEXMA2` | XMA2 audio in a RIFF wave | identified |
| `snd/VO*.spb` | Xbox 360 | `RIFF....WAVEfmt ` | RIFF wave, format tag `0x0165` (XMA family) | identified |
| `snd/*.se3` | Xbox 360 | `SE3 ` | sound-effect bank; entries are named `SEL_TO8_*` | identified only |
| `snd/StrConfig.stp` | Xbox 360 | `SPKD` | stream configuration, lists stream names (`MUSIC`, ...) | identified only |
| `STREAM/*.NUB` | PS3 | not read | per-voice/music stream files (`MUSIC`, `VOBTL`, `VOCHT`, `VOSCE01..10`) | names only |
| `LIB_DATA/SYSPACK.DAT` | PS3 | `FPS4`, mask `0x8D` | FPS4 archive of 3 entries (`SYSTEX.TXM`, `SYSTEX.TXV`, `SYS_HSV_PARAM.DAT`); `tools/svo.py` lists it | parsed |
| `LIB_DATA/SHADER.DAT` | PS3 | `00000002 0004396C` | shader table, big-endian offsets | identified only |
| `D.DAT` | PS3 | ASCII | 13-byte text date, `2009/05/29` | trivial |
| `nxeart` | Xbox 360 | `PIRS` | STFS package (dashboard art) | identified |
| `$systemupdate/system.manifest` | Xbox 360 | `XMNP` | system update manifest | identified |

The game's sound set and video differ by platform (XMA and ASF on Xbox 360, Bink and `.NUB` streams on PS3), while the `.svo`, `SCENARIO.DAT` and string files keep the same container families. [INFERENCE: the game logic reads the same scenario and string formats on both platforms; unverified until an executable is analysed.]
