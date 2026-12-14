# RE:INTEGRAL for PS Vita

A native PlayStation Vita port of **Metal Gear Solid Integral**, built on
[RE:INTEGRAL](https://github.com/Drommedhar/mgs-reintegral), the unofficial
native source port made from FoxdieTeam's recovered C and the PsyZ platform
library. This is not emulation: the game's code is compiled for the Vita's ARM
CPU and draws through its GPU.

> Work in progress. No game data is included: you need your own copy of the
> game. See [Legal](#legal).

RE:INTEGRAL's own documentation (Windows builds, Godot renderer, modding) is
kept in [README.upstream.md](README.upstream.md).

## Features

- Native code with a SceGxm renderer, rendered at 3x internally (2x as an option)
- Native 16:9: the engine widens the field of view, nothing is stretched or
  cropped (the original 4:3 is an option)
- 60 frames per second in most scenes; the PS1 GPU queue on its own core
- Sound through sceAudioOut, reverb and final mixing on another core
- Memory card saves in `ux0:data/mgs`
- Both discs: the port changes the disc by itself when the game asks for the
  other one
- L2/R2 on the front touch screen, or on the rear touchpad
- An options menu started from the LiveArea
- An experimental third-person camera
- Optional precise geometry, as PGXP does in PS1 emulators: models without the
  PS1's polygon jitter and texture warping (see [Precise geometry](#precise-geometry))

## Requirements

- A PS Vita or PS TV with HENkaku (Ensō or h-encore), **Enable Unsafe
  Homebrew** turned on in HENkaku's settings
- `libshacccg.suprx` in `ur0:data/` (extracted with ShaRKF00D): the shaders are
  compiled on the console
- Your own *Metal Gear Solid Integral* Disc 1 (`SLPM-86247`) and Disc 2
  (`SLPM-86248`), each as a single-track MODE2/2352 BIN/CUE image. Disc 2 is
  needed from the end of Disc 1.
- Optional: the [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) plugin
  (under `*KERNEL`), which lets a game use the fourth CPU core: the port then
  moves its log writer and its sound mixing there. The game also runs
  without it.

## Installing

1. Install the VPK of the latest release (`mgs-integral-vita-<version>.vpk`)
   with VitaShell.
2. Copy your disc images to `ux0:data/mgs/`: Disc 1 as `disc1.bin` and
   `disc1.cue`, Disc 2 as `disc2.bin` and `disc2.cue` (the spelling `disk1`,
   `disk2` works too). Each `.cue` file must contain exactly (with `disc2.bin`
   in Disc 2's):

   ```
   FILE "disc1.bin" BINARY
     TRACK 01 MODE2/2352
       INDEX 01 00:00:00
   ```

   An `.ecm` image can be decoded first with `node vita/tools/unecm.mjs image.bin.ecm`.
3. Start the game from its bubble.

At the end of Disc 1, the game shows its disc-change screen: the port puts
Disc 2 in by itself, then press Start. The same happens when a save of the
other disc is loaded, or when NEW GAME needs Disc 1 again. Continue on a Disc 2
save starts on Disc 2 directly. Without `disc2.bin` and `disc2.cue`, the
disc-change screen stays and says what to copy: copy them, then start the game
again from your last save.

The LiveArea shows the version installed, left of the gate. To update, install
the VPK of a newer release over it: the disc images, the saves and the options
in `ux0:data/mgs/` stay.

## Options

With the game closed, the **Options** item at the bottom of the LiveArea opens
the options menu: aspect ratio, internal resolution, precise geometry, render
thread, sound mixing and latency, L2/R2 placement and the camera. The choices
are saved to `ux0:data/mgs/args.txt`, which also accepts RE:INTEGRAL's
command-line options; [vita/args.example.txt](vita/args.example.txt) lists
them all.

The **Continue** item, beside the LiveArea's gate, starts the game at the last
save used, loaded or written (before any, the newest save on the card),
without the title screen. It shows only when there is a save to continue: the
game updates its LiveArea when it starts and after each save. The options
menu has it too (Square).

### Precise geometry

The PS1 snaps every vertex to a whole pixel and lays textures out linearly
across each polygon on screen: models shake as they or the camera move, and
textures bend on large polygons seen at an angle. RE:INTEGRAL records, for
each vertex of a model polygon, its exact position on screen and its depth,
for its modern PC renderer. The Vita port uses them too, through two entries
of the options menu (off by default), also in the pause menu's SETTINGS where
they apply at once, or their options in `args.txt`:

- **Subpixel geometry** (`--geometry-precision`): models are drawn at their
  exact positions on screen, without the polygon jitter.
- **Perspective-correct textures** (`--texture-correction`): the textures of
  models follow the perspective; vertex colours are interpolated as on the PS1.

They apply to the models the game projects (characters, scenery, objects). The
HUD, 2D effects and screen effects are drawn as before. RE:INTEGRAL's third
option, `--depth-buffer`, is not supported.

With subpixel geometry, faces that collapse to a line in whole pixels (seen
edge-on) are a choice, **Thin faces** in the options menu and THIN FACES in
the pause menu's SETTINGS (`--vita-geometry-thin-faces=N` in `args.txt`):

- **Off** (0): culled everywhere, as on the PS1. A hairline can open at a
  joint of a body in some poses, and a silhouette can lose a notch of a few
  pixels.
- **Snake only** (1): drawn on Snake's body, culled elsewhere.
- **Snake and NPCs** (2, the default): drawn on Snake and the other
  characters (guards, bosses, animals), culled in the scenery. No hairline
  at their joints, at no measurable cost at the heliport.
- **Everywhere** (3): drawn everywhere, as RE:INTEGRAL's PC renderer does. In
  the heaviest views they cost up to 5 frames per second at 3x (the heliport
  seen from afar).

Measured on a PCH-1000 at 3x in 16:9, third-person camera: at the dock, 60
frames per second with or without the options; at the heliport, the heaviest
view tested, 59.9 without them and 59.7 to 59.8 with both (now and then a
dropped frame).

## Languages

Integral's English option only changes the subtitles: the item and weapon
descriptions, and some lines, stay in Japanese. A language pack (`.mgslang`)
fixes them with the text of another release of the game, and can also bring
that release's voices and cinematics. Integral stays the game: whatever cannot
be matched stays as Integral has it.

No game file comes with this project, packs included: you build a pack on a
PC from your own discs, with the tools in `vita/tools`. **A pack holds data
from your discs: keep it to yourself.**

### What you can make

| Goal | Discs you need | Options | Pack |
| --- | --- | --- | --- |
| English descriptions | US Disc 1 (`SLUS-00594`) | `--language en --descriptions-only` | about 7 KB |
| Everything in English (descriptions and the lines Integral leaves in Japanese) | US Discs 1 and 2 (`SLUS-00594`, `SLUS-00776`), your Integral Discs 1 and 2 | `--language en --text-only` | about 40 KB |
| German text, voices and cinematics | German Discs 1 and 2 (`SLES-01507`, `SLES-11507`), your Integral discs | `--language de` | about 700 MB |
| French text, voices and cinematics | the two CDs of the French PC release (2000), your Integral discs, US Disc 1 | `--language fr --descriptions "US Disc 1.cue"` | about 700 MB |

`--text-only` works for every language: the text over Integral's voices, in a
pack of a few hundred KB at most.

### Step by step

1. **Get the tools.** Install [Node.js](https://nodejs.org) 22 or later on a
   PC (Windows, macOS or Linux) and download this repository (`git clone`,
   or *Code → Download ZIP* on GitHub). Nothing else is needed.
2. **Make images of your discs**: BIN/CUE with one track, or ISO. Your
   Integral Disc 1 can be the image you copied to the Vita.
3. **Build the pack.** From the repository's folder, for instance:

   ```
   node vita/tools/import-language.mjs --language en --text-only --disc-one "US Disc 1.cue" --disc-two "US Disc 2.cue" --base-one "Integral Disc 1.cue" --base-two "Integral Disc 2.cue" --output english.mgslang
   ```

   ```
   node vita/tools/import-language.mjs --language fr --disc-one "PC CD 1.iso" --disc-two "PC CD 2.iso" --base-one "Integral Disc 1.cue" --base-two "Integral Disc 2.cue" --descriptions "US Disc 1.cue" --output french.mgslang
   ```

   The tool checks each image (it says which disc it expects when one is
   wrong), writes the pack, and next to it a receipt (`.json`) listing what
   was matched. `--descriptions-only` needs only `--disc-one`.
4. **Check it** (optional): `node vita/tools/import-language.mjs --check french.mgslang`
   reads the pack as the game does.
5. **Copy it** to `ux0:data/mgs/` on the Vita (VitaShell, over USB or FTP).
6. **Turn it on**: add these lines to `ux0:data/mgs/args.txt` (the options
   menu keeps them):

   ```
   --text-pack ux0:data/mgs/french.mgslang
   --voice-pack ux0:data/mgs/french.mgslang
   ```

   `--text-pack` alone brings the text over Integral's voices. Remove the
   lines to come back to Integral as it is.

### Notes

- Only the PC release's text could be read, not its item descriptions (its
  executable is protected): `--descriptions` takes them from the Disc 1 of a
  PlayStation release.
- The French PC release's accented letters are written plain, the game's font
  having none, and its subtitles are laid out again for Integral's Codec,
  whose line breaks differ.
- What only Integral has (the help under the difficulty choice, for one)
  stays in Japanese: no other release translates it.
- The tool is a port of RE:INTEGRAL's importer (`tools/import_language.py`);
  its `en` pack is the same byte for byte. `fr` packs regroup some Codec
  subtitles in a way only this port's build follows.

## Controls

The PlayStation layout on the Vita's buttons, L1/R1 on the shoulder buttons.

![Touch controls: L2 on the left quarter of the front screen and R2 on the right quarter, double taps in the centre for the view and the camera follow mode of the TPS view, the edges ignored; or L2 and R2 on the halves of the rear touchpad](vita/docs/touch-controls.svg)

- **L2/R2:** hold a thumb on the left quarter of the front screen for L2 (the
  item window) or on the right quarter for R2 (the weapon window); browse the
  window with the other stick (the right one for L2, the left one for R2) or
  by sliding that thumb. Touches that start on the very edges of the screen
  are ignored (Options → Touch dead zone), so a thumb on a stick does not
  press them. The Options menu can also move them to the rear touchpad (left
  half L2, right half R2).
- **Views:** the original cameras, or an experimental third-person camera
  behind Snake, near or a third farther (Options → Camera for the one at
  start). The right stick turns and tilts the third-person camera. In game, a
  double tap on the left of the front screen's centre cycles the views, on its
  right the third-person follow modes (v1 classic, v2 no limit, v3 recentre,
  v4 smooth, v5 fluid: it follows Snake's path and eases its turns); with the
  original cameras both change the view. Its height follows Snake's eyes,
  which bob as he runs, or (Options or pause menu SETTINGS → Camera height)
  the same smoothed, or steady: the floor under him plus his eyes' height
  smoothed, no bobbing. When a scene takes Snake's place (strapped down for
  the torture, on the rope down the tower, in the jeep of the escape), the
  game's own camera stays. The scenery was built for the original cameras:
  expect holes and missing walls.
- **Codec:** hold Triangle to go through the lines that can be skipped, as if
  Cross were pressed on each (RE:INTEGRAL's Codec turbo, on by default in its
  PC launcher); save screens and questions keep their own buttons.
- **Pause menu:** under PAUSE (Start): SETTINGS, QUICK SAVE, QUICK LOAD and
  MAIN MENU, chosen with the D-pad or the left stick, Cross or Circle to
  confirm. SETTINGS (Right, Cross or Circle) lists what can change in game,
  on two pages: camera and controls (the view, the follow, the camera speed
  and height, the double taps, the touch dead zone, L2/R2), then picture and
  save (subpixel geometry, perspective-correct textures, thin faces and the
  auto save). Up and Down go round a page, L1 or R1 shows the other one;
  Left, Right, Cross or Circle change the selected setting, Triangle comes
  back; changes apply at once and are kept in `args.txt`.
  QUICK LOAD and MAIN MENU (back to the title screen) ask for a second press.
  The quick save is a memory card save, the same as a Codec save, listed by
  the game's load menu: it replaces the save in use (the last one loaded or
  written, from the game's menus or the pause menu), or adds an entry in a
  new game. The quick load loads the save in use. Like a Codec save, a load
  resumes at the entry of the area. A full card with no save in use shows
  CARD FULL. Right on the quick save or the quick load (a triangle marks
  them, as it marks SETTINGS) opens a page listing the saves of a card, the
  one in use marked: a new save or one to save over, the save to load;
  Square erases a save, L1 or R1 shows the other card, Left or Triangle
  comes back. Saving over a save, loading and erasing ask for a second
  press.
- **Controller port 2:** while the game reads the second controller port
  (Psycho Mantis), the first page of the pause menu's SETTINGS ends with
  CONTROLLER PORT (Up from the first line): Cross, Circle, Left or Right
  moves the controls to port 2 and back, as plugging the PS1 controller into
  the other port (F2 or L3+R3 in RE:INTEGRAL on PC). They return to port 1
  by themselves when the game stops reading port 2.
- **Auto save** (off by default; Options → Auto save, or in the pause menu,
  SETTINGS or the first line of its save page): at each new area, once Snake
  is in control, the game saves itself in a slot of its own, Auto Save,
  replaced each time, and says AUTOSAVE COMPLETE, AUTOSAVE FAILED - MEMORY
  FULL (no free block on card 1) or AUTOSAVE FAILED at the top of the screen.
  Every save list shows it first, marked AUTO in orange (the game's load
  menu and Codec saves included); manual saves never write over it (the
  Codec refuses it), the game does not count it as a save, and Continue
  resumes it when it is the newest save. When the Auto Save holds progress
  no other save has (no other save of its difficulty has played as long),
  what would replace it with less asks first, at the moment it is chosen:
  with automatic saves on, NEW GAME once the difficulty is chosen, and
  loading another save from the title screen or the pause menu; and turning
  automatic saves on, in game only if the game in progress is behind it. The
  question shows both saves and offers to go on (the next automatic save
  replacing it), to go on with automatic saves off, or to cancel. Neither
  turning it off nor any answer erases the Auto Save: only the next
  automatic save that works replaces it.

## Known issues

- Thin lines in some cutscenes (the elevator ride at the start of the
  heliport).
- With the French pack, the disc-change screens stay in Japanese.

## Building from source

Needs the [VitaSDK](https://vitasdk.org) (`VITASDK` set), Node.js 20 or later,
CMake 3.16 or later, Ninja, git, and tar with xz support.

```
node vita/build.mjs
```

The output is `vita/build/mgs_vita.vpk`. The build first runs
`vita/bootstrap.mjs`, which fetches the pinned sources into `vita/vendor/`
(ignored by git):

- FoxdieTeam/mgs_reversing and Xeeynamo/psyz at the revisions in
  [sources.lock.json](sources.lock.json), with RE:INTEGRAL's patch stack
  ([patches/](patches)) and then the Vita patches ([vita/patches/](vita/patches))
  applied
- bythos14/SceShaccCgExt at a pinned revision
- SDL3 for the Vita, the VitaSDK package

Options: `--clean` for an empty build directory, `-DVITA_RENDERER=sw` for
PsyZ's software renderer (a reference for graphics issues).

The LiveArea comes from `vita/sce_sys`, made from the RE:INTEGRAL logo by
`vita/tools/make-livearea.mjs`. To use pictures of your own instead,
put `icon0.png` (128×128) and `livearea/contents/` (`bg.png` 840×500,
`startup.png` 280×158, `template.xml`) in `vita/.local/sce_sys`, which git
ignores, then build with `--clean` (the choice is made when CMake configures).
In `template.xml`, `@VITA_RELEASE@` becomes the release's number.

### Changing the game or PsyZ

Edit the sources in `vita/vendor/mgs` or `vita/vendor/psyz`, build and test,
then turn the changes into the Vita patches before committing:

```
node vita/tools/save-patches.mjs
```

### Layout

| Path | Contents |
| --- | --- |
| `vita/src` | The Vita layer: GXM renderer, audio, input, files, threads, options menu |
| `vita/patches` | Changes to mgs_reversing and PsyZ, on top of RE:INTEGRAL's |
| `vita/sce_sys` | LiveArea images, made from the RE:INTEGRAL logo by `vita/tools/make-livearea.mjs` |
| `vita/licenses` | The notice packed with the licenses in the VPK |
| `vita/tools` | RE:INTEGRAL's source generator ported to Node, patch and image tools |
| everything else | RE:INTEGRAL, unchanged apart from `src/mgs_video.c` (HUD anchored to the left or right edge in 16:9) |

## Credits

- [RE:INTEGRAL](https://github.com/Drommedhar/mgs-reintegral) by Drommedhar and contributors
- [FoxdieTeam/mgs_reversing](https://github.com/FoxdieTeam/mgs_reversing), the recovered game code
- [PsyZ](https://github.com/Xeeynamo/psyz) by Xeeynamo and contributors
- [SDL](https://libsdl.org), [VitaSDK](https://vitasdk.org) and its packages
- [SceShaccCgExt](https://github.com/bythos14/SceShaccCgExt) by bythos14

## Legal

*Metal Gear Solid* is a trademark of Konami Digital Entertainment. This project
is not affiliated with or endorsed by Konami. It contains no game data; you
must own the game and use your own disc image.

The PS Vita port's own files (`vita/`) are offered under the
[MIT License](vita/LICENSE). RE:INTEGRAL's files keep the scope stated in its
[LICENSE](LICENSE). The recovered game code and PsyZ keep their own terms,
recorded in [docs/THIRD_PARTY.md](docs/THIRD_PARTY.md): the Vita patches to
PsyZ's MPL-2.0 files are under the MPL-2.0, and SceShaccCgExt is LGPL-2.1.
The VPK carries these notices and license texts in `licenses/`
(`ux0:app/MGSV00001/licenses` once installed), and each release offers the
MPL-2.0 and LGPL-2.1 source as built.
