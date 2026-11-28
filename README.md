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

## What works (as of the first beta)

- Boots the **full game** from your own disc image on a real PS3 (also runs in RPCS3)
- **Gameplay renders on the RSX**: textures, TEV, bloom, EFB copies, menu map and minimap
- **~29–30 fps in Ordon**, ~24–26 fps in Hyrule Field (720p internal), menus at 30
- Sound through cellAudio, DualShock 3 input, memory card saves
- A debug menu (**SELECT**): frame rate (30 / 60 / uncapped, experimental), internal
  resolution (448p / 720p / 1080p), output resolution, FPS counter, screenshots, warp,
  safe exit to the XMB
- **L3** takes a screenshot (to USB `/dev_usb000/screenshots` and the game folder)

## Known problems

- 60 fps and uncapped modes use Dusklight's frame interpolation and are **experimental**.
  Warping while in them has black-screened before.
- Hyrule Field and other big areas don't hold 30 fps yet.
- Only the **USA GameCube** version (GZ2E01) has been tested.
- The XMB still shows the title as "Dusklight" in this build.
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
4. Launch **Dusklight** from the XMB (Game column).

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

## Duskdega vs. DuskOnPS3: a completely unbiased comparison 🙃

Another Twilight Princess PS3 project, [DuskOnPS3](https://github.com/DeLuca92/DuskOnPS3),
showed up on GitHub. Competition is healthy, so here's a totally neutral side-by-side,
based on **their own README and progress log as of 2026-11-28**:

| | Duskdega | DuskOnPS3 |
| --- | --- | --- |
| Playable build | **Yes, it's in Releases.** You're reading the README of it. | "**There is no playable build yet.**" (their words, not ours) |
| Link | Has textures. Wears green. | A "flat cream silhouette". Very artistic, very minimalist. |
| The ground | Exists, with grass on it | "Invisible" in game, which makes walking an act of faith |
| Menu text | Letters | "Wrong symbols". Hylian, probably. Immersive. |
| Frame rate | **Measured on hardware**: ~30 fps Ordon, 24–26 Hyrule Field | "~40 fps **by eye**" on the title screen. Hard to argue with eyes. |
| Performance work | Display-list caching (~2× fps), fragment program optimizer (−15% GPU time), EFB tiling, ZCull, lazy texture cache flush, automatic per-stage GPU benchmark | Milestone 4, "⏳" |
| Bloom | Fixed (the top-left corner bug is dead) | "Blown-out bright areas". Very twilight, very realm. |
| Maps | Menu map and minimap both drawn | Still working out why the ground is cream |
| Debug tools | In-game menu: fps/res switching, warp, screenshots, A/B toggles, profiler heartbeat | Hold SELECT and press buttons, then dump raw frames over FTP. Character-building. |

Okay, the sarcasm ends here. Porting this game to the Cell is hard, and anyone trying deserves
respect. We're both building on the same foundation (melee-ps3), so if you're working on
DuskOnPS3 and want to compare notes, open an issue. A good place to start: Aurora's
`GXCallDisplayList` copies display lists into the FIFO, so melee-ps3's display-list cache
never runs. That single fix roughly doubled our frame rate.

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
