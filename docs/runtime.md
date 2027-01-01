# runtime/: host runtime for the recompiled code

`runtime/` (GPL v3, our own code) is the host side of the recompiled Xbox 360 program: a 4 GiB guest address space, the Xbox 360 kernel and XAM functions the game imports, and the entry call. The recompiled C++ is generated outside the repository (`docs/xenon.md`) and passed to CMake; nothing generated is committed.

## Build and run (x360-jp)

```
tools/xenon_prepare.py x360-jp /var/tmp/tov-input/x360-jp /var/tmp/tov-work/x360-jp /var/tmp/tov-build/xenon
tools/gen_import_stubs.py /var/tmp/tov-work/x360-jp/ppc/ppc_recomp_shared.h /var/tmp/tov-work/x360-jp/kernel_stubs.cpp
tools/xiso.py extract <disc>.iso "" /var/tmp/tov-data/x360-jp        # the disc's data files, read only
cmake -S runtime -B /var/tmp/tov-build/runtime -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE=-O1 \
  -DTOV_PPC_DIR=/var/tmp/tov-work/x360-jp/ppc -DTOV_SIMDE_DIR=<xenon build>/_deps/simde-src/simde \
  -DTOV_STUBS_FILE=/var/tmp/tov-work/x360-jp/kernel_stubs.cpp
cmake --build /var/tmp/tov-build/runtime -j4
TOV_LOG=1 /var/tmp/tov-build/runtime/tov --pe /var/tmp/tov-input/x360-jp/default.pe --data /var/tmp/tov-data/x360-jp
```

The generated code compiles to a 24 MB executable in about 30 s on 4 jobs. `TOV_CACHE` sets the writable directory standing in for the console's cache partition (default `/var/tmp/tov-save/cache`).

## Windows build and run

With `To-Recomp/overlay` next to the repository the build has the in-game menu. `tools/build_toolkit.sh windows <out>` builds, on Linux with the Zig release pinned in
`tools/zig.pin`, everything but the game's code; `tools/package.sh` packs it, and on the Windows machine the archive's `tov-prepare` compiles the game. `tools/windows_run.sh <pack> <default.pe>
<data> <out> [seconds] ['A=1;B=2']` sends the pack and the disc data to the Windows test machine, waits until no other game runs there, starts the game on the
console desktop and brings back `game.log` and the screenshots. The game needs Windows 10 1803 or newer (mirrored views of guest memory); without `TOV_CACHE`, saves
go to `%LOCALAPPDATA%/tov-recomp/save`. The operating system specifics are in `runtime/src/host.cpp`. On Windows the whole guest space below `0xA0000000` is committed
at start (2.5 GiB of commit charge; memory is used only when touched).

## In-game menu

F1, the pad's Guide button or Back + Start open the settings menu of every To-Recomp game, [To-Recomp/overlay](https://github.com/To-Recomp/overlay) over the Vulkan presentation (`src/menu.cpp`). Clone it next to this repository (or set `-DTOV_OVERLAY_DIR`); without it the game is built without the menu and keeps the default settings.

- `packaging/recomplauncher.json` lists the settings; only those the runtime applies are in it: picture shape (16:9 or filled window), full screen, V-Sync, statistics, menu size and language, volume, output device, stick dead zone, controller family, keyboard and pad bindings. It is copied next to the program at build time (`TOREC_MANIFEST` overrides it). The shared entries come from the overlay's fragments; regenerate and check them with `../overlay/tools/sync-manifest.py packaging/recomplauncher.json --fragment ../overlay/packaging/settings-manifest.json --fragment ../overlay/packaging/bindings-xbox360.json --keep aspect --keep glyphs --keep stick_deadzone [--check]`.
- `settings.toml` and `input.toml` are written in `--config <dir>`, else `RECOMPLAUNCHER_DATA`, else `~/.config/tov-recomp` (`%APPDATA%\tov-recomp`).
- Keys are bound by their place on a US keyboard, so WASD stays under the same fingers on any layout. F1 and F11 are not bindable.
- While the menu is open the game sees a controller at rest, and keeps running; on closing, input returns once every button is released.
- Tests: `TOV_KEY_REQUEST=<file>` presses the SDL key names written there, one per line, `+Name` and `-Name` to hold and release (synthetic X11 keys do not reach SDL); `TOV_INPUT_FILE` holds pad buttons, `back start` included. The menu is not in `TOV_SCREENSHOT` pictures (those are the game's frame): capture the window.

## Frame rate

`TOV_GPU_STATS=1` prints every 5 s the frames per second and, per frame, the draws, the vertex megabytes copied and the command processor's time (draws, of which
textures and vertex copies; resolves; swaps; waits for the GPU). `tools/windows_run.sh` also records the machine's load and the game's busiest threads (`load.txt`), and
waits for a quiet machine: a measurement next to another build is worthless. The title runs at 30 frames per second. A lower-quarter street draws 2100 times a frame
and fetches the same vertex ranges several times a frame (predicated tiling among others). Each range is copied to upload memory once per frame, and copied again only
after the title asks for a vertex cache flush over it (`COHER_STATUS_HOST` with base and size), which real hardware requires before drawing rewritten vertices.
Dropping every copy whenever the GPU could have told the game anything (fences, waits, interrupts) copied 40 MB a frame in the lower quarter instead of 10, with
no byte changed. `TOV_GPU_VERIFY_VERTICES=1` found no stale reuse in that street (4.2 million reuses) nor in the title's demo battles (4.6 million). Of the float
constants, only those a shader reads are written. A CPU with a small cache pays for every byte moved: on a desktop with 96 MB of L3 the same work looks cheap.
Measured on the Windows test machine (i7-6700K, GTX 980) before these two changes: 30 fps, 29 fps in that street.

The game waits for the vertical blank with `Sleep(0)` and for the GPU in a loop, two threads that each took a whole core. On Linux they now block until the
vertical blank or the command processor announces progress (`WaitProgress`): on two cores, 31 CPU seconds instead of 190 over 90 s of title and demo, same frame
rate. On Windows they still spin: blocking there, with any timeout tried, gave 29 frames per second instead of 30.

The swapchain takes the sRGB colour space: a Wayland compositor with colour management offers wide ones too, and presenting in one oversaturated the window.

For a report from a player's Linux machine (speed or colours), `sh tools/player_report.sh` runs the installed game twice and collects these figures, the clocks,
the busiest threads, the display settings and the game's own frame.

## Design

- **Guest memory**: one lazily backed 4 GiB mapping; the PE is copied to `0x82000000`; the indirect-call table the recompiler expects sits right after the image and is filled from `PPCFuncMappings`. Indirect calls go through `tov::CallIndirect`, which names any target with no recompiled function instead of crashing.
- **Imports**: every import the recompiled code declares gets a weak stub (generated by `tools/gen_import_stubs.py`) that logs its first call; implementations in `runtime/src/kernel_*.cpp` override them. Run with `TOV_LOG=1` and the log names the next import to write.
- **Threads**: each guest thread is a host thread with its own stack, thread block and `PPCContext`; events, semaphores and waits are host mutex/condition-variable objects behind an Xbox handle table.
- **Files**: disc paths (`game:`, `d:`, the CD-ROM device) resolve case-insensitively into the extracted data directory (read only); `cache:` and the hard-disk partitions resolve into the writable cache directory.
- **Video**: only the display queries and a 60 Hz vertical-blank interrupt delivered to the guest callback. No command processor, no rendering.

## State on x360-jp (measured, 2026-12-21)

The recompiled game runs on the host: CRT start, thread creation, the D3D initialisation (reports a trained GPU), reading `lib_data`, mounting the cache device, enumerating the disc and opening all `.svo` archives. It then asks for the signed-in user (`XamUserGetSigninInfo`, not yet implemented) and keeps running without producing a frame.

## Not done

- Xenos GPU: ring buffer and PM4 command processing, shader translation, a rendering backend (ticket #26). The game cannot show a frame before this exists.
- Audio (XMA decoding, the XAudio render driver) and input (XInput state is reported as not connected).
- About 120 of the 189 imports are still weak stubs that return 0; the user, content (save) and network functions among them.
- `XMsgStartIORequest` implements XAM's XGI app (0xFB) as always-successful (the title sends presence contexts, message 0xB0006, with no Live account), completing an XOVERLAPPED at once when given one; other apps answer ERROR_NOT_FOUND. Ordinal 0x1DF (`KiApcNormalRoutineNop` in the tables) is a no-op: the title hands it the ME_INIT packet it builds at device start-up and writes the packet to the ring itself. Both log under `TOV_LOG`; a title that sends another XGI message (achievements 0xB0008, sessions 0xB0010...) will show it there.
- Only x360-jp has been run. Europe and the undub use the same pipeline and have not been built.

## GPU path (Vulkan)

The command processor (`runtime/src/gpu.cpp`) executes the PM4 stream the title writes: register writes, constants, shader
loads, fences, CP interrupts (delivered on the CPU number the packet names), resolves and swaps. Shaders are parsed by
Xenia's microcode layer (`runtime/third_party/xenia`, BSD 3-clause) and translated to GLSL by `gpu_shader.cpp`;
`renderer.cpp` compiles them in the process with glslang (SPIR-V cached under `$XDG_CACHE_HOME/tov-recomp/shaders`, one file per shader named after a hash of its GLSL text, so a changed translation never finds an older result and a failed compile is never cached), renders into
host images keyed by their EDRAM base and sample pitch (MSAA surfaces are supersampled, so a 4x draw and a 1x resolve of the
same EDRAM area meet in one image; no real EDRAM emulation) and presents the resolved front buffer through SDL3 + Vulkan.

Build needs the Vulkan headers and loader, SDL3 and a static glslang (`tools/build_glslang.sh <prefix>`, then `-DTOV_GLSLANG=<prefix>` next to `-DTOV_FFMPEG`); the game runs without any shader tool installed.

Debug switches (environment): `TOV_LOG=1` (log), `TOV_GPU_DUMP=<dir>` (translated shaders), `TOV_GPU_TRACE=1` (draws,
resolves, textures of frames 150-151), `TOV_GPU_PKTLOG=1`, `TOV_GPU_REGLOG=1`,
`TOV_SCREENSHOT=<file.ppm> TOV_SCREENSHOT_FRAME=<n>` (front buffer of frame n as PPM; `%u` in the name and `TOV_SCREENSHOT_EVERY=<n>` repeat it),
`TOV_GPU_DUMP_RESOLVED=<dir>` (with a screenshot: every resolved surface and render target of that frame), `TOV_GPU_IBLOG=1`,
`TOV_GPU_TRACE=<frame>` (draws, resolves and EDRAM owners of that frame), `-DTOV_TRACE_FILE=<list>` at build
time for guest function tracing (`src/trace.cpp`), `TOV_GPU_DRAWS=<frame>:<first>-<last>[+<step>]` (keep only those draws of a frame,
and of the following frames with `+<step>` more each, to find the draw that makes an image wrong),
`TOV_GPU_VERIFY_VERTICES=1` (vertex copies are reused within a frame until a coherency request covers them: this reports any reuse whose guest bytes changed),
`TOV_GPU_DUMP_TEX=<dir>` (with `TOV_GPU_TRACE=<frame>`: the 8-bit RGBA textures of that frame as PPM), `TOV_GPU_BINLOG=1` (predicated draws),
`TOV_INPUT_SCRIPT=<frame>:<button>:<frames>,...` (presses buttons at presented-frame numbers; `a b x y start back up down left right lb rb`;
for automated tests, say so in a report when a state was reached this way).

`tools/input_script.py` builds that value (single presses, mashing a button over a frame range, left-stick directions `lup ldown lleft lright`).

`TOV_GPU_STALL_SECONDS=N` (default 15, 0 disables): when no frame was presented for N seconds, prints what the command processor was doing (idle, executing, rptr/wptr, last fence and IB, the fence memory words); long loading screens print it too. `TOV_GPU_TRACE_REQUEST=<file>` (with `TOV_GPU_TRACE=<any number>`): creating that file traces the next two frames, so a frame of a running game can be traced; `TOV_GPU_DUMP_TEX=<dir>` then also writes every texture of those frames as raw guest bytes (`<addr>_f<format>_d<dim>_<w>x<h>_p<pitch>_t<tiled>_e<endian>_s<swizzle>.raw`). `TOV_GPU_DRAWS_FILE=<file>`: the file holds `<first> <last>`, only those draws of every frame run (read again each frame), to bisect an image of a running game.

The stall report (`TOV_GPU_STALL_SECONDS`) also prints, once, the guest threads blocked in a kernel wait for two seconds or more (API, object, guest address of the call) and the last 48 command-processor events: `I` indirect buffer (address, dwords, ring position), `F` fence write (address, value), `S` swap-count write, `K` ring kick (rptr, wptr). Packets the processor cannot run (cut by the end of a kick or of an indirect buffer) are logged as `CP dropped ...` and counted in the report.

Tools to tell a slow command processor from other causes: `TOV_GPU_IB_LAG_US=N` sleeps N microseconds before every indirect buffer; `TOV_GPU_SWAP_SLEEP_MS=N` (with `TOV_GPU_SWAP_SLEEP_EVERY=M`, default 60, and `TOV_GPU_SWAP_SLEEP_BURN=1` to spin instead of sleeping) stalls the processor N ms every M-th frame; `TOV_SCREENSHOT_NOWRITE=1` takes captures without writing the file; the capture log line carries the time it took.

`TOV_GPU_FENCELOG=1` prints the ring pointer moves, indirect buffers and fence writes of the command processor (`[gpu]` lines on stderr), to see what the CPU waits for when the game spins in its GPU-hang watchdog (`sub_820B4A60`).

Steering a running game by hand or from a tool: `TOV_INPUT_FILE=<path>` holds the buttons named in that file (same names, space separated; `echo "lup" > f`
holds up, `: > f` releases), and `TOV_SCREENSHOT_REQUEST=<file>` (with `TOV_SCREENSHOT=<name with %u>`) captures the next frame whenever that file is created
(`touch` it; the game deletes it). Scripted frame-based input is not reproducible past the first events (their length varies by thousands of frames); a mashed A
button keeps starting NPC talks in the field, so use these two for exploration. `tools/play_live.py` wraps both for a running game (`pos`, `hold`, `tap`, `mash`, `walk`, `goto X Z`, `seek` until the action hint shows, `shot`; run it with `--help`), `tools/guest_mem.py` reads the guest memory of the running process
(`snap`/`floats`/`track` to find which words move with the character, `read` to print words), e.g. to read the player's position or compare memory before and after an input.

Movies: `movie\*.dat` (ASF/XMV) open like any file; the game's own player decodes the video and drives the XMA hardware for the sound (the title logos, the opening and the attract demo play, with sound when built with `TOV_FFMPEG`; without it they are silent). Checked on x360-jp: logos, title animation and attract demo; the story and ending movies were not reached.

Control flow used for the notes below: Start at frame 2300 and A mashed reach the title menu, NEW GAME, the opening events and the free roaming of Zaphias's Lower Quarter (about frame 6000 on the author's machine).

Saves: content packages live in `<dirname of TOV_CACHE>/content/<device>/<type>/<package>/` (default `/var/tmp/tov-save/content`); one storage device (the host disk). Round trip checked on x360-jp: the menu's Save tab does nothing away from a memory circle (記憶術式, the game's save points; the first one is in the castle prison, after the first battle and the old man's key scene), touching one and pressing A opens the slot list; slot 1 wrote `content/1/00000001/TLSaveData0_00/save.dat` (182440 bytes) and `.display_name`; after quitting the process, CONTINUE lists the slot with its date, place, gald and level, and loading it puts Yuri back at the same coordinates with control. Sound: each frame the game submits to the render driver is 6 channels of 256 big-endian floats stored channel after channel (front left, front right, centre, LFE, surround left, surround right), not interleaved; read interleaved, the first version kept 86 of every 256 samples and played everything chopped at 187 Hz. Check with `TOV_AUDIO_DUMP`: no silent gaps inside a frame, left and right differ. The audio render driver runs and frames play through SDL (`TOV_NO_AUDIO=1` disables it). Music and effects are XMA streams decoded by
`src/xma.cpp` (the hardware's context blocks and register window at 0x7FEA0000) with libavcodec's xma2 decoder: build a minimal static ffmpeg with
`tools/build_ffmpeg.sh <prefix>` and configure the runtime with `-DTOV_FFMPEG=<prefix>`; without it the game is silent. Debug: `TOV_AUDIO_DUMP=<file>` (the
mix as raw stereo float32 at 48 kHz), `TOV_XMA_DUMP=<dir>` (input buffers handed to each context, decodable offline), `TOV_XMA_PCM=<file>` (context 0's PCM). `tools/audio_check.py <file>` measures a capture (level, clipping, stereo separation, gaps).

Controller: the first SDL gamepad is port 0 (standard layout, south = A). Without a gamepad the keyboard is the controller:
arrows = D-pad, WASD = left stick, J/Space = A, K/Backspace = B, U = X, I = Y, Q/E = shoulders, R/F = triggers, Return = Start, Tab = Back.

Texture formats: the common 8-bit, 16-bit, 8888, DXT1-5, DXN and float formats, plus DXT3A and DXT5A (expanded to one 8-bit channel the shaders read as r, r, r, r); CTX1, DXT3A_AS_1_1_1_1, 8_A and 8_B are not supported and `[tov] texture format N ... not supported` names the first fetch that uses one (it is sampled as a placeholder).
Known gaps: no mips for volume textures, EDRAM aliasing only between layouts with the same sample pitch, no memexport, gamma, cube-map face conversion approximated.

**Textures and window** (issue 52). 2D and cube textures are decoded with their mip chain, packed tail included (`gpu_texture.cpp`, layout after Xenia's `texture_util.cc`); the sampler takes the LOD range and bias from the fetch constant. Check a chain with `TOV_GPU_DUMP_TEX=<dir>` plus a traced frame, then `python3 tools/mip_check.py <dir>`: on the Japan title, lower quarter and first battle every level matches the one above (median difference 1.2 to 1.8 of 255, against 27 to 38 for a mirrored control). Depth resolves are implemented. `TOV_GPU_CENSUS=1` logs once each texture format, mip range, gamma flag and render-target format the game asks for; up to the first battle it asks for no gamma, no cube texture and no format the decoder lacks. The window keeps the picture's proportions (black bars) when resized or fullscreen (F11).

## Field facts found with `tools/guest_mem.py` and `tools/play_live.py` (x360-jp, observed on three runs)

- The player's world position is three big-endian floats at guest `0x1030F420` (copies at `0x103118D0`, `0x10313D80`: a ring of three 0x24B0-byte objects the
  game copies between frames, so poking them does not move the character; the simulation state is elsewhere); units are about 1/100 of a metre (running
  speed ~300 per second). Other word triples in the same range are particle effects and bone arrays. Coordinates are per *sector*: entering a sector (the
  garden of the Royal Quarter, the mansion's side porch, the interior) re-bases them, so a jump of thousands of units in one second is a sector change,
  not a bug; a jump of the second coordinate by more than 3000 is a map change (black screen, loading).
- The stick is relative to the camera, and the camera is fixed per sector, so the direction that goes "up" changes from place to place; measure it with a
  short probe (`tools/play_live.py goto` does).
- Balloons (NPC chats, Yuri's own lines such as "I have to hurry and find the blastia core.") freeze the player until A is pressed; they never time out.
  A script that mashes A in the field keeps starting NPC talks, so it looks like the character is stuck. Closing the last line of a talk and pressing A again
  talks again: press A once per line, then walk away.
- Walkable space is narrow almost everywhere (invisible walls along lawns, curbs and balustrades): the Royal Quarter avenue is a corridor about 1000 units
  wide that ends in a wall at about (-17000, -7736, -39400) on purpose; the road that continues on screen is scenery. That wall was first taken for a bug.
- Route from the Zaphias fountain to the first battle (x360-jp, walkthrough "On Mordio's Trail"), each step observed; `tools/route_first_battle.sh` plays it from a New Game (about 15
  minutes). It has not been seen to run through in one go: three runs stopped at the city-exit guard, two went on when the part after the guard was run again, one
  was a real freeze (issue 49), so expect to steer the last steps with `play_live.py`:
  1. Plaza by the painter, along the harbour promenade and past the shop to the Wonder Reporter scene, up the big stairs (map change), the gate scene with the
     two knocked-out guards, free roaming on the avenue at about (-25250, -7096, -31620).
  2. The left path into the mansion's garden is a gap in the curb at z about -33160 on the brick strip: stand there and hold `lleft lup` for one second, then
     `lleft ldown` for one second (the sector changes), then `lleft` 3 s and `lup` 3 s lead to the front door; the arrival scene starts by itself.
  3. After the scene, the porch: go left along it (hold `lleft`) and it turns the corner onto the side veranda; walk `lup` against the wall in small steps until
     the hint "A Enter" appears (the first window says "I can't get in this way", press A again on the next one), the enter scene loads the interior.
  4. Inside: the staircase is at the right of the entrance hall (`ldown lright`, then `lright`, then `lup`); upstairs the walkway is a line from the landing
     (`lleft`) to its end, where "A Enter" opens the locked door (scene with Repede and the mage); then the "A Exit" hint at the foot of the hall, scene with
     the knights Adecor and Boccos, and the tutorial battle starts. The action hint (green pill at the bottom right) appears about a second after stopping.
- Battle (the tutorial fight, observed): the arena, Yuri, Adecor and Boccos render, the camera cuts work, a 10-damage hit is shown.
- **Language (issue 50, empty balloons and tutorial windows, and issue 46, the hint "STR_ VC700").** The game does not read `XGetLanguage` for its text. The
  constructor of its string dictionary (`sub_821C3480`, the object at the global `0x82554580`, language index at offset 16) calls `XGetGameRegion` and keeps the
  Japanese text (index 0) only for the values 257 (`0x101`) and 508 (`0x1FC`); anything else selects the English text (index 1) and, through `sub_82339070`, the `US_`
  sound file names. The runtime used to report the XEX region flags (`0xFD00`), so the Japan disc ran in English. The Japan disc carries English text for the story
  events but **not for the battle talk (`VA070_009` ...) and the tutorial windows**: their English slot is only the voice tag, so the English balloon is an empty shape
  and the tutorial window is not shown at all (what the glyph conversion `sub_821518D8` and the layout `sub_821553E0` are handed, read with gdb: `"\t(VA070_009)"` and
  nothing else). `XGetGameRegion` now returns 257 (`--region` overrides it): the whole game is in Japanese, the `US_` file names are not requested, the skit title on
  the BACK hint is a real string. Dumping a message block from a running game: `tools/guest_mem.py find PID "Enough beating"` (the event script text of the fight sits at
  `0x17cff000`, the battle talk table near `0x188b0000`; every entry has a Japanese and an English variant, `\x04(YUR)` is the speaker, `\t(VS02_010)` the voice).
- Poking the language field of a running game (`/proc/PID/mem`, offset 16 of the object above, to 0) switched the tutorial window and its text to Japanese at once, which
  is how the cause was confirmed; English remains the right choice for a European or American disc, whose region values differ.
- BACK is the skit button. It was first blamed for a freeze (issue 49) that was not tied to it, see "Freezes".

## Battle models: the knights' faces (issue 50): not a bug

Adecor and Boccos are drawn with almost featureless faces in the first battle: skin, a mouth (Adecor's is red), an eyebrow arc and a closed-eye line on Boccos in profile.
That is how the game draws them: a screenshot of the same fight from the Definitive Edition (https://qiqoe.com/pic/tov-boss-bokos-adecor-zaphias.webp) shows the same blank faces,
and Yuri's face, which has the same shader, textures and draw layout, renders with eyes, brows and mouth. The face parts are separate draws (fetch 0 a DXT1 colour texture,
fetch 1 a DXT5A mask, 8 the toon ramp; pixel shader `ps edee7017206c0d2b`, which multiplies the brightness by `2 * mask * ramp`), and parts of a model that are meant to be
hidden (the open mouth of a closed-mouth pose) sit inside the head and are removed by the depth test: with the depth test off (`nodepth` below) they show up.
Checked while looking for a defect: DXT5A decoding, swizzles, DXT1 alpha, depth function and depth bias (a bias of 262144 float32 steps toward the camera changes nothing on the face).
The renderer now also emulates `PA_SU_POLY_OFFSET_*` as a per-draw depth bias (the title sets scale 0, offset 2^-24 on 615 of 625 draws of a frame).

`TOV_GPU_TWEAK_FILE=<file>` (read again at the first draw of every frame) is for experiments on a running game: `bias <constant> <slope>` adds a depth bias to every draw
(negative moves toward the camera), `nodepth <first> <last>` turns the depth test off for those draws (numbered as in `TOV_GPU_DRAWS_FILE`). A frame of the first battle is
drawn twice, once per predicated tile (draws ~243-317 for the left tile, ~494-568 for the right one), and the character pixel shader is dumped by `TOV_GPU_DUMP=<dir>`.

## Freezes (issue 49)

Cause found (the freezes of 2026-12 and earlier): the title shares state with its graphics interrupt handler through **spin locks**, and `Kf/KeAcquireSpinLock*` were
no-ops. The handler `sub_820B1580` runs on the command-processor thread (source 1, once per `PM4_INTERRUPT`) and on the 60 Hz vertical-blank thread (source 0). Its source-1
branch calls the callback the driver left in the write-back block (`dev+10900` = `0xad023000`: word 0 is a per-processor *pending mask*, words 4/5 the callback and its
argument) and then clears its processor's bit in that mask under `KeAcquireSpinLockAtRaisedIrql(dev+10904)`. The thread side sets the bit under the same lock. Without a
lock the read-modify-write of the two sides sometimes overlapped, a bit stayed set (`0xad023000` read `0x10`: processor 4) or the callback state was lost, and the driver
then waited for an acknowledgement that never came: the guest game thread spins in `sub_820B1298` ("wait for fence", D3D's "The GPU is hung!" report every 5 s) while the
command processor is idle with `rptr == wptr`. Fixes: spin locks are real locks keyed by the guest address (`kernel_misc.cpp`) and the handler is run one at a time per
processor (`RunInterrupt`, `guest.cpp`; the vertical-blank and the command-processor threads used to run it concurrently on the same processor).

Checked and not the cause: the guest's `sync`/`lwsync`/`eieio` (the recompiler emits nothing for them; the 8 `sync` of the title are in L2-locking code around `sub_820C99E0`
and the GPU library, none in the job system), the kernel waits and signals (the stall report shows every worker blocked on an unsignalled job queue, which is normal
when the game thread is the one waiting), polygon offset (see below), and the capture path (`TOV_SCREENSHOT_EVERY`, fixed earlier: one burst read of the upload memory).

Evidence kept: before the fix a stalled game showed `[dev+10900]` word 0 = `0x10` with no interrupt in flight, the D3D swap queue full (`dev+21624` head 0, `dev+21628` tail 6,
`dev+16560` swap calls 6 ahead of the GPU's swap count), and `The GPU is hung!` with CPU fence ahead of GPU fence. After the fix one route run to the first battle plus the time spent in the battle intro ran 100000 swaps without a stall (earlier builds stopped after 2000 to 60000 swaps,
on average about 40000): a limited sample. A later run (`SKITS=1 tools/route_first_battle.sh`, skits started with BACK in the lower quarter and on the avenue, then idle in the battle intro) reached 268000 frames without a stall. Report one if you see it.

Seen from the other side earlier: one run had the command processor stuck in `WAIT_REG_MEM` on that same word (`0xad023000`, expected 0x10, found 0); `gpu.cpp` logs the
scratch registers and the write-back memory when a wait is stuck.

What the stall report prints now (`TOV_GPU_STALL_SECONDS`, once): the guest threads blocked in a kernel wait for 2 s or more with the state of the object they wait on
(event signalled, semaphore count, dispatcher signal), the guest threads (index, xapi, routine), the last 96 signal and wait operations
(`S` event set, `R` semaphore release, `W` wait begins, `D` wait done with its status, `T` thread end; thread index, object, guest address of the call), and the last 48
command-processor events. A wait that is not in the journal's `D` list is still blocked. The signal journal alone did not show a lost wake-up: the idle workers wait for jobs
nobody posts because the game thread is the one blocked, so use the backtraces below as well.

- The blocked list of the report only shows **kernel waits**. A frozen game thread usually spins in guest code (`sub_820B1298` fence wait, `sub_820B4A60` command-buffer
  space wait), so it is not listed; get it from the backtraces. The thread `sub_823E17A8`, waiting on 8 events from `sub_82148DE0`, is a service thread that waits
  like this in a healthy game too: it is not a sign of a freeze (issue 55 was this misreading).
- Starting points for reading a frozen game: the stall report plus `gdb -p PID -batch -ex 'thread apply all bt 14'` (attach when `no frame for 10 s` appears; the game stays
  alive, so read its memory with `tools/guest_mem.py read/find`), and reading `dev` (guest `0x1005f580`): `+10896` fence pointer, `+10900` interrupt hand-shake block,
  `+10908` next fence, `+10952` ring position, `+16560` swap calls, `+21624`/`+21628` swap queue head/tail. `tools/guest_mem.py find PID --word 0x1005F580` finds pointers.
