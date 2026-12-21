# Tales of Vesperia recomp

## Language

- **Release**: one platform and one region or edition of the game (`x360-jp`, `x360-us-undub`, `ps3-jp`, `switch-us`); the unit the launcher installs. Listed in `dumps.toml`.
- **Dump**: a file or folder the player owns that holds a release: `retail`, `demo`, `dlc`, `translation` (a fan-modified copy of a retail one).
- **Port**: Vesperia exists as several programs: the Xbox 360 original (2008), the PlayStation 3 version (2009, Japan only, "Premium" content added), and the 2019 Definitive Edition (Switch, PS4, Xbox One, Windows). They share story and data design, not code. Treat each as its own program.
- **SVO**: the game's container archives on Xbox 360 and PS3 (`*.SVO`, `SCENARIO.DAT`, `SND/*.SPB`).
- **UNDUB**: the fan build that puts the Japanese voices into the US Xbox 360 game. A `translation` dump of the Xbox 360 USA release, shipped as loose files with a modified `default.xex` (two variants, `DISPFIX` fixes the display).
- **Japan/Korea, Asia**: the Japanese Xbox 360 disc covers Japan and Korea; the PS3 "Japan Asia" disc carries the same `BLJS10053` content as the Japan disc.
- **Plain input**: what `prepare` accepts. Xbox 360: a decrypted, decompressed PE of `default.xex`. PS3: a decrypted ISO or `PS3_GAME` folder holding a decrypted ELF. Switch: extracted `exefs` and `romfs` folders.

## Rules

- Nothing derived from a game is committed: no ROM, no executable, no disassembly, no extracted data. Hashes in `dumps.toml` are the only game-related facts.
- No decryption code or keys (collection rule). A XEX, a SELF, a PKG or an NCA is never decrypted here; the tools identify them and say what to supply instead.
- Heavy jobs one at a time (`nice -n 19 ionice -c3`); a retail ISO is read-only input and never modified.
