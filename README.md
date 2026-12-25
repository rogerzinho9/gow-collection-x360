# God of War Collection — Xbox 360 port

A native Xbox 360 homebrew port of the PS Vita's *God of War Collection*. The games' ARM code is statically recompiled
to C (VitaRecompiler/Nativ), compiled for the Xbox 360's PowerPC (Xenon), and runs on a runtime that reimplements the
Vita's system (kernel, files, NGS/ATRAC9 audio, controls) and translates GXM to the Xenos GPU.
`xsdk` produces an unsigned `.xex`: an RGH/JTAG console is required.

**No game file is in this repository.** The recompiled modules, the `.img` images and the data (`exec/`,
`System.psarc`) come from your own copy of the Vita game (PCSA00126).

## Current status

Both games run on a **real Xbox 360 RGH/JTAG console** and on **X360 Mobile** (a Xenia-based emulator for Android).
**Both have been played from start to finish on the console:** God of War on 16 December 2026, God of War II on 21
December 2026, through its last fight and credits and back to the collection menu.

| | Playable (estimate) | Status |
|---|---|---|
| **God of War** | **100% of the story** (polish left) | Collection menu, menus, cutscenes and gameplay work; played through on a real Xbox 360, from the ship through Athens, the Desert of Lost Souls, Pandora's Temple and Hades back to Athens and the end (16 December 2026); on a real Xbox 360 it now holds 30 fps in light, medium and heavy scenes (21 December builds, 30 minutes measured: under 27 fps 1.4% of the time); the controller vibrates. Left to do: the graphics in [known issues](#known-issues) |
| **God of War II** | **100% of the story** (polish left) | Starts from the collection menu, cutscenes and gameplay work; played on the console from Rhodes past the Steeds of Time, the Island of Lakhesis, the Barbarian King, Perseus and Icarus to Atlas (19 December 2026), then past the Palace of the Fates, the Kraken, the Phoenix, Lakhesis and Atropos to the Mirror of Fate (20 December, 97 minutes without a stop), and on to the end: the last fight, the final cutscenes, the credits and back to the collection menu (21 December, 56 minutes without a stop). Left to do: the graphics and sound in [known issues](#known-issues) |

The percentages are the story played through on the console, not how much of the code is done, nor that every optional area and mode was tried:

| Part | GoW | GoW II |
|---|---|---|
| Boot, collection menu and switching between games | ✅ | ✅ |
| Game menus (title, pause, options, power-up) | ✅ | ✅ (less tested) |
| Cutscenes (Bink videos) with correct colours | ✅ | ✅ |
| Smooth cutscenes (videos converted to MPEG-1, `movies_x360/`) | ✅ | ✅ |
| 1280x720 cutscenes (optional, `movies_x360_720p/`) | ✅ not yet checked on the console | ✅ four played on the console, 0.7% of the frames late |
| Gameplay | ✅ played from the ship to the end | ✅ played from Rhodes to the end |
| Audio (music, voices, effects) | ✅ | ✅ |
| Language: English, Brazilian Portuguese or Spanish (the console's language) | ✅ | ✅ |
| Saving | ✅ saves made on the console load | ✅ saved on the console |
| Xbox controller and button icons (A/B/X/Y, LB/RB, controls screen) | ✅ partly | ✅ partly |
| Graphics on the console | ✅ fog correct; see [known issues](#known-issues) | ✅ fog correct; Typhon's scenery right (seen on the console, 21 December); see [known issues](#known-issues); snow fixed, not yet checked on the console |
| Performance on the console ([measurements](#speed-on-the-console)) | ✅ 30 fps in light, medium and heavy scenes; under 27 fps 1.4% of the time (21 December builds, 30 minutes measured in two sessions, up to ~1,000 models on screen) | ✅ 30 fps in light, medium and heavy scenes; under 27 fps 0.8% of the time, every minute at 29.4 fps or more on average (20 December build, 84 minutes measured from the Palace of the Fates to the Mirror of Fate); from the Mirror of Fate to the end, under 27 fps 0.2% of the time (21 December, 56 minutes) |
| Performance on a phone (X360 Mobile emulator) | ⚠️ ~22 fps in Pandora's Temple (20–26; 16 December), 17–20 fps fighting on the ship; held back by the phone's GPU | ⚠️ ~22 fps in light scenes (16–26; 16 December), 13–18 fps in Rhodes (~700 models) |
| Real Xbox 360 console | ✅ runs | ✅ runs |
| Whole game from start to finish | ✅ played through on a real Xbox 360 | ✅ played through on a real Xbox 360 (19–21 December) |

### Speed on the console

Measured on a real Xbox 360 from the `gow: times:` lines the port logs every 5 seconds. The game kept the Vita's 30 fps
limit in these builds. Each row gives the median of three periods: the builds of 10 and 11 December 2026 (308 samples), the build of
13 December (1,433) and the build played on 14 December (434). In brackets, the range holding 80% of that last build's
samples; "models" are the 3D draws in a frame.

**30 to 60 fps on a real Xbox 360:** since the 15 December build the game may run faster than the Vita's 30 fps. With
the 60-or-30 switch (about 5 hours of God of War, 15 and 16 December) it was at 60 fps 20–30% of the time and at 30
elsewhere. With the 30–60 mode and the 16 December optimizations (48 minutes from Pandora's Temple to Hades, the
evening of 16 December) every frame is shown as soon as it's ready:

| Scene | Median fps | Time at ~60 fps |
|---|---|---|
| Light (under 300 models) | 58.7 | 59% |
| Medium (300–600) | 41.4 | 23% |
| Heavy (600+) | 27.8 | 0% |
| Whole session | 48.9 (45.8 a minute on average, 66% of the frames at 60) | 39% |

The logic thread still needs 22 ms a frame in medium scenes and 32 in heavy ones (16.7 for a steady 60).

Since the build after that session, the 30–60 mode keeps a steady cadence instead of jumping frame by frame between 60
and 30: 60, 40, 30, 24 or 20 fps, picked from how long the game's frames take. Each frame stays on screen for as long as
the game time it advanced, so the world moves at the same real speed at every cadence (before, a run of fast frames
after a slow scene could look like the game speeding up). The first build of it (59 minutes on the console, Hades to
the end) was too cautious: light scenes fell from 59 to 37 fps with the same work per frame. The next build drops the
safety margin, slows down only after 6 heavy frames in a row (at once for a big jump) and speeds up after 20 calm
frames; not yet measured on the console.

| Scene | God of War | God of War II |
|---|---|---|
| Light (100–300 models: menus, small rooms) | 30.0 → 30.0 → 30.0 fps (29.9–30.1) | 30.0 → 30.0 → 30.0 fps (29.5–30.1) |
| Medium (300–600) | 21.0 → 30.0 → 30.0 fps (27.9–30.2) | 29.6 → 29.9 → 30.0 fps (25.8–30.2) |
| Heavy (600–800) | 18.2 → 25.1 → 28.2 fps (25.2–30.2) | 19.8 → 24.7 → 22.2 fps (18.2–28.7) |
| Very heavy (800+) | 17.4 → 22.9 → 21.9 fps (20.0–27.3) | 16.9 → 22.1 → 22.1 fps (19.7–23.6) |

For comparison, on 1 December 2026 fights in God of War II ran at 8–10 fps on the console. The sessions don't go through
the same scenes, so small differences mean little, and the last build has few samples of heavy scenes (67 in God of War,
23 in II). The 13 December build still locked heavy scenes to 25 fps; later ones have no such lock. The
heavy-scene work listed first below is newer than these figures and has not been measured on the console yet.

**God of War II, the build of 19 December** (55 minutes on the console, from the bog to Atlas), beside the one before it
(25 minutes, 18 December). The scenes differ between the two:

| Scene | Median fps | Under 27 fps, before | Under 27 fps, now |
|---|---|---|---|
| Light (100–300 models) | 30.0 | 2% | 3% |
| Medium (300–600) | 30.0 | 14% | 4% |
| Heavy (600+) | 28.4 | 39% | 44% |
| Whole session | 30.0 | 20% | 12% |

The heavy scenes are still not steady: the worst ran at 16 fps, where drawing takes 45 ms a frame, up to 17 of them
converting 40,000 to 50,000 effect vertices.

**The second build of 19 December** (77 minutes, from Atlas on), with less work a draw. Other scenes again, and only 18
samples of heavy ones:

| Scene | Median fps | Under 27 fps |
|---|---|---|
| Light (100–300 models) | 30.0 | 2% |
| Medium (300–600) | 30.0 | 19% |
| Heavy (600+) | 26.8 | 50% |
| Whole session | 30.0 | 6% |

**The 20 December build** (84 minutes measured, from the Palace of the Fates to the Mirror of Fate), with the native
particles, the uniforms written straight into the draw queue and the effect sprites on the fast path:

| Scene | Median fps | Under 27 fps |
|---|---|---|
| Light (100–300 models) | 30.1 | 1% |
| Medium (300–600) | 30.0 | 0.5% |
| Heavy (600+) | 30.0 | 1% |
| Whole session | 30.0 | 0.8% |

Against the session before it, scenes of 700–900 models went from 24.4 to 29.9 fps on average (under 22 fps: 43% of
the time to none) and those over 900 from 23.7 to 29.6; the particle thread's work fell by about half and the Render
thread's by about a third. The effect-sprite hitches (149 in the session before) are gone.

In scenes of the same size, submitting the models fell from 4.2 to 2.5 ms a frame and looking for changed vertices from
2.0 to 1.4. The slow moments left are fights with effect sprites (see the vertex conversion below) and scenes where the
game's logic (30–43 ms) and particles (up to 27 ms) take the time.

**The second build of 20 December** (lighter mutexes and function lookups, native particle rings), on the console on 21
December. God of War II from the Mirror of Fate to the end (56 minutes), God of War from a new game (11 minutes):

| Scene | God of War II: median fps | Under 27 fps | God of War: median fps | Under 27 fps |
|---|---|---|---|---|
| Light (100–300 models) | 30.0 | 0.7% | 30.0 | 0% |
| Medium (300–600) | 30.0 | 0% | 30.0 | 1.6% |
| Heavy (600+) | 30.0 | 0% | 30.0 | 0% |
| Whole session | 30.0 | 0.2% | 30.0 | 1.6% |

The heavy scenes have few samples (44 in God of War II, 28 in God of War), and the frame rate is held at 30 in medium
and heavy scenes on purpose, so it doesn't jump between 30 and 60.

**God of War with the 21 December build** (stencil shadows on the ground), on the console the same evening: a second
session of 19 minutes, with up to ~1,000 models on screen. Together with the 11 minutes above, 30 minutes:

| Scene | God of War: median fps | Under 27 fps | Samples |
|---|---|---|---|
| Light (100–300 models) | 30.0 | 1.5% | 68 |
| Medium (300–600) | 30.0 | 1.3% | 157 |
| Heavy (600+) | 30.0 | 0% | 97 |
| Whole session | 30.0 | 1.4% | 354 |

Against the 16 December build (48 minutes from Pandora's Temple to Hades, 28 fps at the median in heavy scenes and
under 28 fps 12% of the time), heavy scenes now stay at 30. The slowest 5 seconds ran at 19.7 fps, in a medium scene.
The shadows did not bring the heavy scenes under 30.

### Framerate changes

- **Native particles and draw uniforms (20 December, measured above).** Each particle sprite is worked out in VMX
  and each draw's uniforms are written straight into the draw queue; both are checked against the game's own code
  first (600 sprites, 2000 draws) and go back to it on any difference.
- **Effect sprites' vertices on the fast path (measured on the console with the 20 December build).** The sprites that show the
  screen through them keep their colours as four floats, which the fast vertex conversion didn't take: 0.88 microseconds
  a vertex on the console against 0.08 for the others, some 12 of the 20 ms a frame that the conversion took in the
  worst fights. They now go through it, and so do models whose vertices carry a lone byte (a bone number) or three.
- **Less work a draw in crowded fights** (19 December): textures that don't change are checked an eighth at a time, small
  models skip the emulated path's setup, shader literals are set only when the shader changes, and vertices rewritten
  every frame are read once instead of twice.
- **Floats read and written in groups** (19 December, `tools/float_groups.py`): the games' memory is little-endian and
  the Xenon's float registers can't swap bytes, so each float goes through memory once more and waits for it. The waits
  are now shared by up to 8 floats. Measured on the console: 130 clocks to read and write a float by itself, 46 to 48 in
  a group. In God of War II's medium scenes the logic thread went from about 24 to 19 ms a frame (different scenes).
- **Heavy scenes, newest code (not yet measured on the console).** A draw copies only the shader parameters its program
  and its vertices' bones really use, and a fragment parameter block equal to a recent draw's is reused: 25–30% less
  time in that step on X360 Mobile, where the total fps did not change. Drawing now starts on its own thread, and
  trials of the slower Render thread are rarer and end early.
- **Game code rewritten for the Xbox's processor** (build of 13 December 2026). The recompiled functions passed every
  register through memory on each call, which costs the Xenon dozens of cycles per read. Arguments and results now go in
  registers, comparisons became direct comparisons and needless stack saves are gone. One large God of War II file went
  from 358,618 to about 126,000 instructions; the game's XEX shrank from 38 to 18 MB.
- **Less work per draw.** Each program's vertex format and shaders are resolved once rather than at every draw, and
  models drawn by the game's own shaders skip the emulated path's setup. With both changes, on X360 Mobile in the same
  scene: in God of War the main thread went from 37–42 to ~25 ms a frame and drawing from 23–33 to 12–14 ms; in II, from
  ~45 to ~27 ms and from ~19 to ~14 ms. The fps don't change there, since the phone then waits for its GPU; on the
  console, where that wait is zero, the gain is in the table above.
- **No freeze when God of War II's menu opens.** The first 3D draw read the whole shader pack from the USB drive (3.8 s
  stopped) and the first text read the font (~1 s). Both are now read in the background from the start, in large blocks.
  Confirmed on the console: the shaders are ready in 0.9 s without stopping the game.
- **Background logging.** Each line was written to the USB drive by the game's own thread, costing milliseconds just as
  something new appeared in the scene.
- **Cheaper locks.** Uncontended locks no longer wake the queue or look up eight thread variables (2 to 6% of the main
  thread, about a thousand calls a frame).
- **Textures and parameters.** Mip levels are computed two channels at a time and shader parameters copied in blocks.
- **30 fps is the target in every scene**: the 25 fps lock of heavy scenes is gone.
- **30 to 60 fps, as fast as the console goes** (new, 16 December): every frame waits one vblank at least and is shown
  as soon as it's ready; its game time is the real time the frame before took, in whole vblanks (1, 2 or 3, the
  remainder carried on), so the world keeps to the real time at any frame rate between 20 and 60. Before, the game went
  to 60 fps only under 13.5 ms of work a frame and fell back to 30 at once above 16: in a 4-hour console session of
  God of War it was at 60 for 20% of the time, at 30 elsewhere. A steady 60 everywhere isn't there yet: the game's
  logic thread needs 18 ms a frame at the median on the console (under 16.7 is needed). Every minute the log gives the
  average frame rate and the share of frames at 60 (`vita: frame rate: last minute ...`). `switch_60.txt` beside the
  XEX brings back the 60-or-30 switch; `30fps.txt` keeps the Vita's 30 fps limit (where `speed.txt` applies).
- **Vector rotations as float copies** (new, 16 December): the games' `vext` (a turn of a vector's lanes, used in their
  matrix code) went through a byte array, which kept the whole function's registers in memory; among those functions
  was the busiest of God of War's logic in the console's profile. Now copies of floats: 29 more functions keep their
  registers as float locals, and each XEX is about 200 KB smaller.
- **Vector math without memory round trips** (new, 16 December): the games' NEON math (matrices, skinning) turned
  each result into its bits to store it and back into a float to use it; on the Xenon both are a load-hit-store stall.
  The results now stay floats (the same bits). On the phone the logic thread of God of War II took ~5% less a frame.
- **Core 0 kept for the logic thread** (new, 16 December): the drawing thread tries its other places (hardware threads
  3 and 1, or inside Render) whenever the game is under 60 fps, not only under 28 as before. In the console session it
  had settled on hardware thread 1, the second half of the logic thread's core, and was never tried elsewhere again.
- **Textures made on their own thread** (new, 15 December): a new texture of 128x128 and up (an enemy, an effect, a
  room) is decoded and its mip levels made on hardware thread 5; the drawing thread only uploads the result. It used to
  stop drawing for 5–45 ms per texture (a 512x512 one: ~23 ms on the console). A texture the game rewrites is drawn as
  it was until its new version is ready; a new one's draws wait a frame or two. `sync_textures.txt` beside the XEX
  restores the old way.
- **Drawing picks the fastest core.** In scenes above 35 ms a frame, the port times drawing on the Render thread and on
  a thread of its own on other cores, and keeps the faster one for that console. In scenes above 600 models on the
  console, its own thread gave 25.9 fps against 21.7 on Render in God of War, and 22.4 against 19.8 in II (the latter
  with only 3 Render samples).

### God of War

Screenshots of both games on X360 Mobile, in Portuguese (12 to 14 December 2026).

| | |
|---|---|
| ![Menu](docs/screenshots/gow1_menu.jpg) | ![Athens](docs/screenshots/gow1_atenas.jpg) |
| ![Altar with the RT prompt](docs/screenshots/gow1_altar.jpg) | ![Kratos in front of a chest](docs/screenshots/gow1_bau.jpg) |
| ![The giant Ares over the battlefield of Athens](docs/screenshots/gow1_ares.jpg) | ![The temple's floor before the giant Ares](docs/screenshots/gow1_templo.jpg) |

### God of War II

| | |
|---|---|
| ![Menu](docs/screenshots/gow2_menu.jpg) | ![Rhodes](docs/screenshots/gow2_rodes.jpg) |
| ![Fighting in Rhodes](docs/screenshots/gow2_combate_1.jpg) | ![Fighting in Rhodes](docs/screenshots/gow2_combate_2.jpg) |
| ![Typhon's cave](docs/screenshots/gow2_caverna_tifao.jpg) | ![Snow outside Prometheus's mountain](docs/screenshots/gow2_neve.jpg) |

### Recently fixed

- **Water and heat that show the screen through them** (21 December, not yet checked on a screen). The cherub fountain's
  stream in God of War II and the heat and blows of the fights read the screen behind them to bend it. The port gave
  them a plain program, which drew the whole screen, tiny, inside every drop and spark: blotches at the middle of the
  screen. They now run the game's own program, reading the screen's texture at the size the game expects.
- **Sparks with a black dot in the middle** (21 December, not yet checked on a screen). The games' pixel programs leave
  colours up to 2 and alpha unclamped; the Vita clamps them before blending, Xenos didn't, and an alpha over 1 made the
  sparks subtract what was under them. Every pixel program's colour is now clamped to 0..1, as on the Vita.
- **An RT over the dialogues** (21 December). The font's K, as in "KRATOS", was taken for the R of a key label.
- **Sharper dialogue letters** (21 December). The font is sampled from a finer mip level.
- **The port's credit** in the collection menu's credits, under Sanzaru's line.
- **Shadows on the ground** (21 December, checked on X360 Mobile, not yet on the console). Both games cast Kratos's and the
  enemies' shadows with stencil volumes, which the port left out: nobody had a shadow. The GXM stencil state now reaches
  Xenos in every draw path, two-sided, so the volumes run on the GPU.
- **The Amulet of the Fates' green filter in God of War II** (21 December, checked on X360 Mobile). Its three full-screen
  passes were read wrong: a two-value scale taken as a colour lost its blue and alpha, so the filter didn't show. The bloom
  uses the same scale, and it came out yellow.
- **The gorgons' quick time event showed a Y** when it asked to turn the stick, in both games. The gold arrow draws itself
  bit by bit, and on the way it has as many indices as the PlayStation's triangle.
- **One style for the port's own texts** (21 December). "Collection Menu" and the controls screen use the games' own
  letters, and the controls screen is in the player's language. The Vita's two sticks no longer show on it.
- **RT in God of War's messages and upgrade menu.** Messages about chests said RB and now show the same RT as the doors; an LT
  no longer appears over the orb count.
- **"R2" under the RT (God of War):** the prompt to press R2 again and again (doors past the second hydra) showed the
  PlayStation's key at each press. It now stays RT. Checked on the PC test build in 48 pictures; not yet on the console.
- **"L1 + R1" as LB + RB (God of War II):** the prompt to press both (Atlas) kept the PlayStation's keys, with an "LT"
  flashing over the L1. It now shows the Xbox buttons, moving with the key presses. Checked on the PC test build; not
  yet on the console. The font's space was also being read as an "L", which may have been the RT seen over subtitles.
- **Missing music (both games):** the music's position was counted wrongly for stereo streams, and the sound library ran
  out of room to follow it. The error is gone from the console's log of God of War II (1,058 lines before, none now).
- **1280x720 cutscenes:** optional conversions (`tools/movies_720p.sh`), decoded on three hardware threads and drawn at
  the display's size.
- **Vibration (both games):** the Vita has no motors, but the games still work out the DualShock's vibration (hits,
  levers, the Rage...) and write it to a pad block nothing sends. The port now gives those values to the Xbox
  controller's motors (the large one to the left motor, the small one to the right). `no_vibration.txt` beside the XEX
  turns it off. Confirmed on the console (16 December).

- **A stall every 10 seconds (both games):** the port looked for its `gpu_debug.txt` diagnostics file every 300
  frames; on the console a missing file costs 28–45 ms. It is now looked for once, and again only if it was there.

- **Slow moments with 60 fps on (both games):** the game still waited two vblanks a frame, so in the 60 fps mode the
  frames stayed at 30 fps with 1/60 s of game time each, and the world moved at half speed. The frame now waits one
  vblank in that mode. Seen in the console log of 15 December.
- **R2 still showing when RT is pressed again and again (God of War):** at each press the game draws the key's box
  lit and, for a while, its label "R2" alone. A lit box where a key was a moment ago is now that key, and a label
  alone is taken for up to 2 seconds after it (20 frames before: the console still showed "R2" now and then, 16
  December). The console log of the end of the game still showed it: at a press the game also writes "R2" in its gold
  font with a shadow, a few pixels outside the box at rest. A key's letter or digit is now taken up to 8 pixels around
  the box (other text keeps the old 3). Not yet checked on the console.
- **A and X on the Rage of the Gods meter (God of War):** its blue and green pieces, bottom right, have the same shapes
  as the cross and the triangle; after the first fix (15 December) a second check still turned them into a green A and
  a blue X on the console. The meter's corner is now left as the game draws it in both. Seen right on X360 Mobile.
- **Black earth thrown by the giant Ares (God of War, Athens):** the dust of the earth he scoops up came out as a black
  cloud. Its shader keeps near-black colours and stacks its clouds into a blob; that dust is now drawn the port's own
  way, lighter and see-through. Seen fixed on X360 Mobile; not yet checked on the console.
- **A and X during the Rage of the Gods (God of War):** pieces of the effect were taken for quick time event buttons.
  In God of War a prompt is now replaced only on its stone disc (the red "press repeatedly" ring excepted). Not yet
  checked on the console.
- **Snow outside Prometheus's mountain (God of War II):** the flakes were hard white blobs with dark rims. The game sends
  them with an alpha test that keeps only their core; the PS2 also drew the soft part, without its depth, and that part
  is now drawn after the scene's solid meshes (for snow only). The fog, a pixel off what it covers, left the dark rims, and is now aligned. Seen fixed on X360 Mobile; not yet checked
  on the console.
- **See-through floor before the giant Ares (God of War, Athens):** the battlefield's soldiers and fires showed through
  the floor's gilt ring and Omega symbols. Their texture's alpha is gloss, not transparency, and the mesh was blended by
  it. Solid meshes with such a texture are now drawn opaque. Seen fixed on X360 Mobile; not yet checked on the console.
- **"Press repeatedly" buttons:** the B of chests and quick time events no longer spins. It faces the player and is
  pressed in and out, in both games. Seen on the PC test build in God of War; not yet checked on the console.
- **Medusa's Gaze and vanishing enemies:** when petrifying, the game swaps the enemy's shaders, and 1152 character
  shaders read the bone matrices two words too early: the model vanished or stretched into lines. Fixed in
  `tools/spv2glsl.py` and **confirmed on the console**. An old `shaders_x360.pack` has to be rebuilt.
- **Saving in GoW II:** after you accept to save, the game asks "Create new God of War II file?" with **No** already
  selected, so pressing A twice cancelled silently. The port now answers Yes and the game goes straight to the save list.
- **GoW II tutorial:** "Light Attack" showed B; it now shows X (the game draws that square in red).
- **Save dates** (they appeared as 1905): the date conversion and the files' dates were fixed.
- **Spanish:** used when the console is set to Spanish. These are the American release's (En/Fr/Es) official texts, menus and
  voices: the game loads them by itself when the system answers "Spanish". The copies in `es/` replace the PlayStation
  button names with the Xbox ones and repair God of War's texts, which lost letters after accents.
- **Brazilian Portuguese:** the games start in the console's language (Settings > System > Language): Portuguese
  gives Brazilian Portuguese, Spanish gives Spanish, any other language English. In Portuguese, the health warning, menus, subtitles, tutorials and texts of both games come from the Android
  version's translation, applied by this repository's tools (`tools/make_translation.py`, `tools/flp_labels.py`,
  `tools/make_font_ptbr.py`) to copies of the game files in `pt-BR/`. The font gained `ã` and `õ`, and accented capitals
  appear as accented small capitals (`VOCê`), because the game font uses the accented capitals for button icons. The
  language is written to `language.txt` and carries over to `gow2.xex`.
- **PS2-style controls:** the port presents itself to the game as a PS TV, which has real L2/R2/L3/R3 buttons and
  doesn't use the touch panels: LB block, RB grab/interact, LT magic, RT open chests, doors and mechanisms, LS + RS Rage
  of the Gods. In GoW II, RT also interacts, as in GoW I. Menu icons appear as Xbox buttons. `handheld.txt` next to
  the XEX brings back the Vita's mode.
- **Smoother, sharper cutscenes:** the MPEG is decoded on its own thread, a few frames ahead, and handed to the GPU ready
  (it used to drop to ~18 fps on the console). Videos are enlarged to the screen with a bicubic filter and slight
  sharpening instead of bilinear.
- **Even game speed:** the simulation step follows real time in smoothed, alternating 1/30 and 1/20 s steps, without
  abrupt speed changes in fights (`fixed_step.txt`: a fixed 1/30 s step; `real_step.txt`: the game's original step).
- **GoW II crash on the console:** a function-call optimisation wrote old values back to registers after some internal
  jumps, and the script interpreter read a null name. It now applies only to ordinary calls; checked with 1.7 billion
  registers verified in a PC test build.
- **Chests, save altars and enemies that never appeared:** the code analysis cut some functions of both games in two, and
  the second half lost the return address, leaving objects created by the level without a type: in GoW II the chests and
  the altar did not exist, nor did the button prompt. `tools/join_functions.py` joins those functions before the code is
  generated. In the PC test the chest opens, the altar saves and the save returns to the altar; in GoW I the game goes on
  past Athens' two cyclopes with iron balls into the next area.
- **Rage icon:** the meter's drawing no longer gets a B button on top of it.
- **Quick time event buttons:** A, B, X and Y appear animated (being pressed) over the game's stone disc. The 3D circle
  that floats in the scene (enemies ready for the finishing blow) became a B. "Press repeatedly" follows the game's
  rhythm, and the L1, R1, L2 and R2 keys become LB, RB, LT and RT in messages too. The stick and the arrows keep the
  game's drawing.
- **God of War's interact prompt:** chests, doors and altars show the name RT, with no remains of R2.
- **Line drawings:** the game's draws made of lines, once left out, now appear.
- **God of War's magic:** the screen turned orange during Poseidon's Rage. The game swaps the fog for one that subtracts
  colour, and the port added it; the scenery now darkens and the lightning lights it up.
- **GPU memory:** the texture and mesh pool went from 64 to 80 MiB. It used to fill up in fights and magics and drop
  hundreds of items at once. On the console it still fills up now and then (about 20 times in a session).
- **Performance:** no frameskip, the game's threads spread over the three cores, game memory in a linear window, cheaper
  function calls and vertices copied to the GPU 8 bytes at a time.
- **Kratos's face in GoW's menu:** it no longer flickers or shows patches. The models' second light was written to the
  wrong place in the shader parameters and changed from one draw to the next.
- **Crash after some minutes:** the vertex ring wrote past its own end.
- **Cutscenes:** they fill the screen, without the original video's black borders.

### Anti-aliasing

The 3D scenes (the world, Kratos and the enemies) are drawn with 2x MSAA in the Xbox 360's eDRAM: the GPU's resolve
averages two samples a pixel, so the edges of Kratos, the pillars and the scenery are no longer jagged. The 2D surfaces
(HUD, menus, the fog's factor) stay at one sample. On the console MSAA is nearly free on the GPU (the frame rate is
limited by the CPU); on X360 Mobile it costs the phone's GPU, so `no_antialias.txt` turns it off there.
`antialias4.txt` asks for 4 samples. Both games use 2 samples by default (God of War II since the 23 December build).

Since 25 December the game's frame also goes through FXAA on its way to the TV (both games): it smooths what MSAA
can't, such as alpha-tested hair, leaves and grilles, and the steps left by enlarging the 720x408 scenes to 1280x720.
Away from the edges the picture is sharpened slightly against the enlarging's softness. `no_fxaa.txt` turns it off.

### Portuguese dub

In Brazilian Portuguese both games can play with a fan dub, taken from the PS2 releases' dubbed discs (dub by Darlan
War, credited in the collection menu's credits). `tools/make_dub.py` reads the discs' speech (VAG / VPK) and the
cutscenes' sound (PSS), and writes:

- the pt-BR psarcs with each dubbed line in place of the English one. There is no ATRAC9 encoder, so each line is an
  .at9 of the game's own shape holding IMA ADPCM, which `hle_ngs.c` decodes;
- `pt-BR/movies_dub/<game>/.../<name>.gdb` for each cutscene, played in place of the Bink movie's own sound.

Each dubbed line is brought to the loudness of the Vita line it replaces, and each cutscene to the Vita movie's
(`tools/at9dec.c` decodes the Vita's lines for the measure). A movie whose PS2 cut is not the Vita's keeps its own sound,
and so does a dubbed line that is all but silent. The dub's files come from the user's own discs and are not in this
repository.

### Known issues

- **The mountains behind the giant Ares (God of War)** were also reported wrong on the console. They look right on X360
  Mobile, so this is still open.
- **Sounds missing near the end of God of War II.** For about 10 minutes, before the return to Rhodes, the game's sound engine ran
  out of voices on the console (55 streamed sounds not started, 917 "Insufficient effect resources"), so some effects or
  voices may not have played. Seen in one session. Voices with nothing left
  to play are now released (21 December), but the shortage was not reproduced off the console, so this is not confirmed fixed;
  the log now says what holds the voices if it happens again.
- Some models, the sky or the floor flicker for a frame on X360 Mobile; this has only been seen there.
- **Save dates** come from the Xbox's clock. If the console's clock is wrong (without a battery it goes back to 2005),
  saves get the wrong date: set the time in the system settings.
- In GoW II in Portuguese, "Espartano" on the difficulty screen touches the "(Normal)" beside it when selected (the menu
  has fixed columns for the shorter English name).

## Installing on the console (RGH/JTAG)

One folder on the USB drive or hard disk, like other homebrew games, opened through `default.xex`:

```
God Of War Collection/
  default.xex      collection menu + God of War
  gow2.xex         God of War II (the menu opens it when you choose GoW II)
  cover.jpeg       cover
  eboot.img gow1.img gow2.img libc.img libfios2.img
  System.psarc
  shaders_x360.pack
  xbox_font_gow1.bin xbox_font_gow2.bin
  exec/            the games' data (from the Vita)
  pt-BR/           the translation (see "Translation"): System.psarc, exec/gow1_psp2_SCEA.psarc,
                   exec/gow2_psp2_SCEA.psarc, xbox_font_gow1.bin, xbox_font_gow2.bin; without it, Portuguese uses the
                   English files. With the Brazilian Portuguese dub (see "Portuguese dub") the psarcs carry the dubbed
                   lines, and movies_dub/ the dubbed cutscenes' sound
  es/              Spanish (see "Spanish"): exec/gow1_psp2_SCEA.psarc, exec/gow2_psp2_SCEA.psarc; without it, Spanish
                   uses the game's original texts, with the PlayStation button names
  language.txt     (made by the game) the language in use: en, pt-BR or es
  handheld.txt     (optional, empty) the Vita's controls (L/R and touch panels) instead of the PS TV / PS2 ones
  no_antialias.txt (optional, empty) turns anti-aliasing off (on X360 Mobile it costs the phone's GPU: 22 -> 15 fps)
  antialias4.txt   (optional, empty) 4 samples a pixel instead of 2 (uses most of eDRAM; untested on the console)
  30fps.txt        (optional, empty) 30 fps at most even with 60fps.txt
  60fps.txt        (optional, empty) lets both games go up to 60 fps where a scene is light (since 25 December both
                   run at 30 fps by default, as on the Vita)
  no_fxaa.txt      (optional, empty) turns the FXAA on the final picture off
  hd_scene.txt     (optional, empty) draws the 3D scenes at 1280x720 instead of 720x408 (slower on the console)
  movies_x360/     the converted cutscenes (tools/convert_movies.sh): without it, videos play through Bink and stutter
  movies_x360_720p/  the same at 1280x720 (tools/movies_720p.sh), optional: played instead when there
  draw_thread.txt  (optional) fixes where drawing runs instead of letting the game choose: "0" on the Render thread,
                   "1", "3" or "5" on a thread of its own on that hardware thread
  old_cores.txt    (optional, empty) threads on the cores as before, to compare performance
  no_lazy_memory.txt (optional, empty) hands over all the memory the game reserves at once, as before
  frameskip.txt    (optional, empty) the game's original time step, which skips frames when it's slow
```

The game writes its log in the same folder: `default.log` (collection menu), `gow1.log` and `gow2.log`, with the free
memory and what went wrong, if anything did. Every 5 seconds a `gow: times:` line gives the fps, the frame time, and the
busy and waiting time of the game's two parallel threads: main (logic) and Render (drawing), and how long the Particle
Thread works a frame (main waits for it each frame). Waits above 40 ms appear as `gow: long wait:`.

## Building

Nothing of the game comes in this repository: the recompiled code, the data, the converted shaders and the cutscenes are
generated locally from your own copy of the Vita's God of War Collection (PCSA00126) and must never be published.

### 1. Tools

- The [xsdk](../xsdk) SDK and its PowerPC toolchain (`powerpc-xsdk-elf-gcc`), following `xsdk/docs/GETTING_STARTED.md`.
- CMake ≥ 3.20, Ninja and Python 3.
- About 100 GB free and some patience: each XEX takes ~45 min to compile from scratch (the recompiled code has millions
  of lines).

### 2. Local inputs

```
../xsdk/          the SDK
../gow_recomp/    the game's recompilation: eboot/, libc/, libfios2/, gow1_linked/, gow2_linked/, img/
```

Each game's C comes from Nativ's `recomp.py`, after joining the functions the analysis cut in two (without this, GoW II's
chests and altars don't appear):

```sh
python3 tools/join_functions.py ../gow_recomp/gow2_linked/gow2.data.json ../gow_recomp/gow2_linked/gow2.joined.json
python3 <nativ>/recompiler/recomp.py gow2.joined.json gow2.c --split 16 --module gow2
python3 tools/namespace_module.py gow2_ ...     # the same for gow1
```

### 3. Compiling the two XEXs

The toolchain file's path can't contain spaces (xsdk's link flags aren't quoted); if the project's folder does, use a
link:

```sh
ln -sfn "$(realpath ../xsdk)" ~/xsdk_link
TC=/path/to/toolchain                    # the folder with bin/powerpc-xsdk-elf-gcc
REC="$(realpath ../gow_recomp)"
COMMON=(-G Ninja -DCMAKE_TOOLCHAIN_FILE=$HOME/xsdk_link/cmake/xsdk.cmake -DXSDK_TOOLCHAIN="$TC"
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DGOW_MENU_RECOMP_DIR="$REC"
  -DGOW_GOW1_ENTRY=0x810983cc -DGOW_GOW2_ENTRY=0x810c7c30)
cmake -S . -B build-stage1 "${COMMON[@]}" -DGOW_LINK_GOW1=ON -DGOW_LINK_GOW2=OFF   # -> default.xex
cmake -S . -B build-gow2   "${COMMON[@]}" -DGOW_LINK_GOW1=OFF -DGOW_LINK_GOW2=ON   # -> gow2.xex
cmake --build build-stage1 -j2 && cmake --build build-gow2 -j2
```

Outputs: `build-stage1/gow_collection.xex` (becomes `default.xex`) and `build-gow2/gow_collection.xex` (becomes
`gow2.xex`). Before compiling, the generated code goes through `tools/vfp_big_endian.py` (VFP registers in big-endian),
`tools/call_protocol.py` (reduced call protocol), `tools/call_registers.py` (calls through registers), `tools/flags.py`
(direct comparisons), `tools/neon_locals.py` and `tools/recomp_hooks.py` (parts replaced by native code or fixes).

### 4. Putting the game folder together

Copy the two XEXs and the data to a folder laid out as in "Installing on the console" above: `default.xex`, `gow2.xex`,
the recompilation's `*.img` images and `System.psarc`, the decrypted game's `exec/`, `shaders_x360.pack`, the
`xbox_font_*.bin` fonts and `movies_x360/` (see "Cutscenes").

### Translation (Brazilian Portuguese)

The texts come from the ps2 version's translation (that project's `games/gow/traducoes/pt-BR/fontes/`: `gow1.txt`,
`gow2.txt`, `rotulos_gow1.tsv`). The tools here write translated copies of the game's files, which go to `pt-BR/` on the
USB drive and never to the repository:

```sh
F=.../traducoes/pt-BR/fontes; O=pt-BR
tools/make_translation.py gow1 gow_decrypted/exec/gow1_psp2_SCEA.psarc $F/gow1.txt $O/exec/gow1_psp2_SCEA.psarc $F/rotulos_gow1.tsv tools/rotulos_gow1_extra.tsv
tools/make_translation.py gow2 gow_decrypted/exec/gow2_psp2_SCEA.psarc $F/gow2.txt $O/exec/gow2_psp2_SCEA.psarc \
    tools/mensagens_gow2_extra.txt
tools/make_translation.py system System.psarc $O/System.psarc      # the health warning
tools/make_font_ptbr.py xbox_font_gow1.bin $O/xbox_font_gow1.bin   # ã and õ in the font
tools/make_font_ptbr.py xbox_font_gow2.bin $O/xbox_font_gow2.bin
```

In the Xbox fonts (the main ones and those in `pt-BR/`), the messages' `[R2Button]` ("Press and hold [R2Button] to open
chests") comes out as the source font's LB, while the PS TV's R2 is on RT. To change it, for each font:
`tools/make_font_r2.py xbox_font_gowN.bin xbox_font_gowN.bin`.

### Spanish

The American release (En/Fr/Es) already has the official Spanish. These copies go to `es/exec/` on the USB drive and
never to the repository:

```sh
tools/make_translation.py es gow1 gow_decrypted/exec/gow1_psp2_SCEA.psarc es/exec/gow1_psp2_SCEA.psarc
tools/make_translation.py es gow2 gow_decrypted/exec/gow2_psp2_SCEA.psarc es/exec/gow2_psp2_SCEA.psarc
```

### Cutscenes

The recompiled Bink 2 decodes about 3 frames a second on the console, so the cutscenes are converted once to MPEG-1
(played by `runtime/vita/movie.c` with pl_mpeg; Bink still provides the timing and the sound). The conversion uses the
x86 test build (`host_test/`): the game's own Bink decodes each frame and ffmpeg encodes it. There are 114 videos, 2.1 GB,
about 4 hours with 3 in parallel. The output is game data: it goes to the USB drive, never to the repository.

```sh
tools/convert_movies.sh host_test/menu gow_recomp/img gow_decrypted movies_x360 3
```

The two games are in separate XEXs because the console gives a title 480 MB: one XEX with both had 80 MB of code, and
memory ran out with what the games reserve at start-up.

For 1280x720 cutscenes, run `tools/movies_720p.sh movies_x360 movies_x360_720p` and put `movies_x360_720p/` beside
`movies_x360/` (keep both: the sound and timing still come from the game's own files, and a console that can't keep up goes
back to the 720x480 ones by itself). They are enlarged from the game's 720x480 videos, so they get cleaner rather than more
detailed. Four of them were played on a real console (19 December 2026), with 0.7% of the frames late.

## Layout

| Folder | Responsibility |
|---|---|
| `runtime/recompiler/` | The recompiled modules' ABI, helpers for the generated code (big-endian) |
| `runtime/vita/` | The Vita runtime: kernel, threads, files, NGS/ATRAC9, GXM (`gxm_soft.c`) |
| `graphics/xenos/` | Xenos GPU: buffers, textures, render targets, shaders (`gxm_gpu.c`, `shaders/`) |
| `platform/xbox360/` | Title life cycle, controller |
| `memory/` | The Vita's address space and heap |
| `games/gow1/`, `games/gow2/` | Each game's profile |
| `assets/xbox_ui/` | Xbox button art, controls screen and cover |
| `tools/` | Big-endian conversion, art and title database generation |
