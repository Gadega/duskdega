# Duskdega: Dusklight for the PS3

**The Legend of Zelda: Twilight Princess, running natively on a real PlayStation 3.**
Built on [Dusklight](https://github.com/TwilitRealm/dusklight) (the PC port of the
[zeldaret/tp](https://github.com/zeldaret/tp) decompilation), with a GameCube GX → RSX renderer.

> [!WARNING]
> **THIS IS A VERY EARLY BETA.** Expect crashes, wrong graphics in places, frame drops,
> half-finished debug features, and save files that may stop working between builds.
> It runs and it's playable, but it's not finished. Don't report bugs as if it were a
> finished product (we know it isn't).

> [!IMPORTANT]
> **No game data is included, and none ever will be.** You need your own legally dumped
> GameCube disc of Twilight Princess. Don't ask for ROMs/ISOs and don't open issues
> linking to them.

---

## What works (v0.2.0 beta)

- Boots the **full game** from your own disc image on a real PS3 (also runs in RPCS3)
- **60 fps at native 1080p** in nearly every place we test: the game runs at 30 Hz and an SPU
  builds a second, in-between picture for every frame, which the RSX renders at full
  resolution. On our replay benchmark (22 places across the game) about **99.8%** of pictures
  are on time.
- **Starts at 60 fps with 1080p internal and output resolution** (a TV that can't show 1080p
  keeps its own mode, and the internal resolution follows it)
- Frame rate modes: 30, 60 and uncapped (with V-sync off, up to ~80–90 fps at 720p)
- Internal resolution 448p / 720p / 1080p and output resolution, switchable while playing
- Rendering on the RSX: textures, TEV, bloom, screen copies, heat haze and other indirect
  effects, grass, menu map and minimap
- Heavy work moved to the SPUs: in-between pictures, culling, grass vertex lighting, audio mixing
- Sound through cellAudio, DualShock 3 input, memory card saves
- Debug menu (**SELECT**), grouped into Display, Audio, Capture, Warp and System: frame rate,
  V-sync, internal/output resolution, FPS counter, screenshots, warp, restart, safe exit to the XMB
- **L3** takes a screenshot (to USB `/dev_usb000/screenshots` and the game folder)
- The XMB icon is the official Twilight Princess logo, built from your own disc image on first
  launch (no game art is shipped), and the game exits cleanly back to the XMB

### New since v0.1.0

- 60 fps at 1080p (was ~30 fps at 720p), uncapped mode, V-sync option
- Grass is visible (it was missing in v0.1.0)
- Fixed: exit to XMB black screen, void-out freeze near the Hyrule Field bridge, black floating
  shape over the gorge bridge, sky flicker, shadow flicker, twilight pond ghosting
- Fixed: the Goron Mines' heat haze doubling Link and streaking the edges at 60 fps
- Fixed: the minimap's dark border was drawn in steps instead of a soft fade
- Palace of Twilight went from 28 fps to 60

## Known problems

- **First wolf transformation:** two players reported a crash or black screen the first time
  Link turns into a wolf. We have not reproduced it yet; a save from just before it would help.
- A few spots still dip below 60 at 1080p: Upper Zora's River (~54 fps), some Faron Woods views,
  parts of Hyrule Field.
- Only the **USA GameCube** version (GZ2E01) has been tested.
- Anything not listed above: assume it may be broken. Logs help (see below).

---

## Running it on a PS3

You need a PS3 with **HEN or CFW** and a way to copy files to it (FTP via webMAN MOD/multiMAN,
or a USB stick).

1. Download **`Duskdega.pkg`** from the [Releases](../../releases) page.
2. Copy it to the PS3 and install it (Package Manager → Install Package Files).
3. Copy your Twilight Princess disc image (**`.rvz`, `.iso` or `.gcm`**) into
   ```
   /dev_hdd0/game/DUSK00001/USRDIR/
   ```
   (`/dev_hdd0/game/DUSK00001/` works too). The first image found there is used.
4. Launch **Duskdega** from the XMB (Game column).

If no disc image is found, the game shows an error message instead of booting.

**Logs:** every run writes `/dev_hdd0/game/DUSK00001/log.txt` (and `/dev_usb000/dusklight_log.txt`
if a USB stick is plugged in). Attach the log when reporting a problem.

---

## Building from source

The repo holds **only our code and patches**: the PS3 platform layer and renderer in `ps3/`,
and diffs in `patches/` against pinned upstream commits. `tools/setup.sh` fetches everything
else.

| Path | What |
| --- | --- |
| `ps3/` | PS3 platform layer: boot, disc images (RVZ/ISO/GCM), DVD, cellAudio, pads, memcard, VI pacing, debug menu, profiling, the RSX backend (`rsx_backend.c`) |
| `patches/dusklight.patch` | game / JSystem changes (big-endian host, PS3 paths, perf hooks, map fixes, …) |
| `patches/aurora.patch` | Aurora GX/OS changes (display-list calls, copy addresses, big-endian, …) |
| `patches/melee-ps3.patch` | changes to melee-ps3's GX→RSX code (FP optimizer, ZCull, tiling, profiling, …) |
| `patches/abseil.patch`, `patches/tracy.patch` | small PS3 fixes / Tracy zones mapped to our profiler |
| `third_party/webgpu-headers` | `webgpu.h` (BSD-3-Clause, WebGPU-Native), only to satisfy includes |

### Steps (Windows host, which is what we use)

1. Get the sources (Git Bash or WSL):
   ```bash
   git clone https://github.com/Gadega/duskdega && cd duskdega
   ./tools/setup.sh
   ```
2. Download **`ps3-sdk-v0.28.8-windows-x86_64.zip`** from
   [FirebirdTA01/PS3DK v0.28.8](https://github.com/FirebirdTA01/PS3DK/releases/tag/v0.28.8)
   and extract it to `.ps3-sdk/ps3-sdk-v0.28.8-windows-x86_64/`.
3. Have **CMake ≥ 3.25** and **Ninja** on your `PATH`.
4. Run `tools\build.bat`. You get `Duskdega.pkg` and `EBOOT.BIN` in the repo root.

For quick iteration on a console you don't need to reinstall the pkg: just FTP the new
`EBOOT.BIN` over `/dev_hdd0/game/DUSK00001/USRDIR/EBOOT.BIN`.

---

## Credits

- [zeldaret/tp](https://github.com/zeldaret/tp): the Twilight Princess decompilation
- [TwilitRealm/dusklight](https://github.com/TwilitRealm/dusklight): the native port we build on (CC0)
- [encounter/aurora](https://github.com/encounter/aurora): GameCube/Wii SDK layer (MIT)
- [Mayo1970/melee-ps3](https://github.com/Mayo1970/melee-ps3): the GX FIFO decoder and RSX backend
  our renderer is forked from (GPL-2.0-or-later), with parts from Dolphin
- [FirebirdTA01/PS3DK](https://github.com/FirebirdTA01/PS3DK): the PS3 toolchain and SDK
- Terminus Font by Dimitar Toshkov Zhekov (SIL OFL 1.1), used for the debug menu
- Built with a lot of help from [Claude Code](https://claude.com/claude-code)

## License

**GPL-2.0-or-later** (see [LICENSE](LICENSE)), because the renderer derives from melee-ps3's
GPLv2+ code. The upstream projects keep their own licenses.

The Legend of Zelda: Twilight Princess is © Nintendo. This project is not affiliated with or
endorsed by Nintendo, Sony, the Dusklight team, the zeldaret project or melee-ps3's author.
It contains no game data.
