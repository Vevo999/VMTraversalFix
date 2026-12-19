# Valor Mortis Traversal StutterFix

![Valor Mortis Traversal StutterFix](docs/cover.png)

**English** | [Português](README.pt-BR.md)

*Fixes traversal and camera-turn stutters, the December 2026 launch crash.*

**Download:** [latest release](../../releases/latest) (`VMTraversalFix-1.1.5.zip`). Current version: **1.1.5** (supports the 18/12/2026 game patch; settings auto-detected per PC).

## Recommended setup for a smooth game
- **SCSKiller** for **shader compilation stutters** (PSO caching / shader precompile).
- **Valor Mortis Traversal StutterFix** (VMTraversalFix, this mod) for **traversal stutters** (streaming, loading new areas, turning the camera).

The two were built to work together: VMTraversalFix does not touch D3D12, DXGI, Streamline or PSOs, so it never conflicts with SCSKiller. Ultra+ is optional; the mod works with or without it.

## No visual downgrade - only improvements
VMTraversalFix does **not** lower any graphics setting, resolution or texture quality. With the game on Epic, the image stays Epic or better:
- **Sharper textures at an angle**: anisotropic filtering x16.
- **Less pop-in**: LODBoost keeps models at full detail farther away and draws objects and grass farther.
- **Cleaner image**: no motion blur, chromatic aberration or film grain (turn any of them back on in [Visual] if you like them).
- Shadows, Lumen and Nanite run at the game's own quality. Their update rate is only spread out during loading and for 1 second after a hitch, which is hard to notice and prevents the stutter.
- The stutter fixes work on loading and memory (preload, GPU buffer reuse, time-sliced streaming), not on image quality.

## What it does
- **Automatic pak preload**: reads the game files into RAM before the main menu. It checks your RAM, disk type (SSD/HDD) and CPU and decides how much to load. With 64 GB it loads everything; with 16-32 GB only what the game uses most; on an HDD it does not hold the game.
- **No more camera-turn stutters**: keeps GPU buffers and render targets alive instead of destroying and re-creating them.
- **Smoother streaming**: spreads area loading over several frames and delays garbage collection right after a hitch so two spikes don't stack.
- **Launch crash fix** for the 10/12/2026 patch (Blueprint call to a missing New Game+ function).
- **Less pop-in** (optional): `[Quality] LODBoost = auto (by VRAM) | 0 game | 1 high | 2 max`
- Anisotropic filtering x16, no motion blur, no chromatic aberration, no film grain.
- **Crash protection**: if the game closes twice in the first 90 s, the mod enters safe mode. If the game updates, the version-specific fixes switch themselves off and the rest keeps working.

## Everything the mod does (full list)
**Preload / traversal [Prewarm]**
- Reads the game's .ucas/.pak files into the Windows file cache before the menu, using several threads.
- Removes unbuffered reads from the pak files, so the game actually uses the preloaded cache.
- **Learns trails**: records what the game reads while you walk (VMTraversalFix.trails) and, when you enter an area, warms up the data that comes next (look-ahead).
- Auto mode picks the preload size, number of threads and whether to hold the game a few seconds before the menu, based on RAM, SSD/HDD and CPU.

**Streaming and loading [Adaptive] [Extra] [Quality]**
- Area loading time per frame follows the real frame headroom: small while you play, large during loading screens and doors (faster loads).
- Right after a hitch, loading drops to the minimum for 1 s and scheduled garbage collection waits 0.5 s, so two spikes never stack.
- Actors leaving a cell are processed a few per frame instead of all in one frame.
- More IoStore decompression threads and a bigger buffer.
- Texture streaming runs in parallel with level ticking; texture and Nanite pools sized from your VRAM.
- Distant models (HLOD) of the next area are warmed a few frames before they appear.

**Camera-turn stutters [RootFix] [Adaptive]**
- GPU buffers stay cached for 900 frames instead of 30 (the game freed and re-created them each time you turned the camera).
- Bigger minimum render target pool and pooled render targets, so textures are not re-created mid-frame.
- D3D12 RHI pool for UAV/render target textures and longer cache for transient resources (Unreal's own settings, no D3D hooks).

**GPU spikes [Extra]**
- Sky capture split over several frames; shadow cache, Lumen card captures and Nanite page uploads spread out.
- **AdaptiveRender**: shadows, Lumen and Nanite run at full game quality while the frame has headroom; the limits only kick in during loading and for 1 s after a hitch.
- Unreal PSO cache is not flushed every 60 s (removes a periodic spike).
- NVIDIA Aftermath/breadcrumbs off (less CPU cost, same image).

**Image [Visual] [CVars] [Quality]**
- Anisotropic filtering x16.
- Motion blur, chromatic aberration and film grain off (works without Ultra+).
- LODBoost: models keep full detail farther away and objects/grass draw farther (less pop-in).

**Frametime [Frametime]**
- Windows power throttling off for the game, 1 ms timer resolution, above-normal priority for the process and for GameThread/RenderThread/RHIThread.
- Large memory blocks are freed on a separate thread (technique used in the Jedi Fallen Order fix).
- Minimum RAM reserved for the game (capped at 25% of your RAM).
- The game keeps running smoothly when it loses focus.

**Stability [CrashFix] [Safety]**
- Fixes the main menu crash of the December 2026 patch (null Blueprint call).
- Crash guard: two early exits in a row put the mod in safe mode (delete VMTraversalFix.guard to leave it).
- Every memory write is checked against the game build; on another build those parts switch off and the log says so.
- With Ultra+ installed, runtime settings are handed to Ultra+ instead of being applied twice.

**Diagnostics [Profiler]**
- VMTraversalFix.log shows what was applied, average fps, 1% / 0.1% lows and hitches. Profiler=1 also notes where the game spent time on big hitches (off by default).

## Requirement
[Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases) (x64) by ThirteenAG. Download **Ultimate-ASI-Loader_x64.zip** and rename **dinput8.dll** to **winmm.dll**. Skip this if you already use an ASI loader in this game.

## Installation - Windows
1. Open the game folder:
`...\steamapps\common\Valor Mortis\ValorMortis\Binaries\Win64\`
(the folder with ValorMortis-Win64-Shipping.exe)
2. Put **winmm.dll** (the ASI loader) there.
3. Extract **VMTraversalFix.asi** and **VMTraversalFix.ini** there.

The first launch can take a few extra seconds while files are preloaded.

## Installation - Linux / Steam Deck (Proton)
1. Same files and folder as Windows.
2. Steam > Valor Mortis > Properties > Launch Options:
`WINEDLLOVERRIDES="winmm=n,b" %command%`
3. If VMTraversalFix.log shows VRAM 0 MB, set your VRAM in the ini: `[CVars] VRAMMB=16384`

*Linux/Proton support has not been tested yet. Feedback is welcome.*

## Main settings (VMTraversalFix.ini)
Everything is commented in the ini. Delete the ini to restore defaults.

```ini
[Prewarm]
Auto=1            ; 1 = decides preload by your RAM/SSD/CPU, 0 = use the manual values

[Quality]
LODBoost=auto     ; auto (16 GB+ VRAM -> 2, 10 GB+ -> 1) | 0 game | 1 high | 2 max

[Visual]
NoMotionBlur=1
NoChromaticAberration=1
NoFilmGrain=1
```

## Compatibility
- Windows 10/11 64-bit, NVIDIA, AMD or Intel GPUs.
- Works with SCSKiller (recommended) and with or without Ultra+. With Ultra+ installed, the mod hands its runtime settings to Ultra+ so they don't fight.
- Memory-level fixes are mapped for two game builds: 27271468 (December 2026) and the 18/12/2026 patch. On any other build they turn off automatically (the log says so) and everything else still works.

## Uninstall
Delete all VMTraversalFix.* files (and winmm.dll if you added it only for this mod).

## Building from source
The mod is a single C++ file with no dependencies besides the Windows SDK.

**MinGW-w64 (Linux, WSL or MSYS2)** (tested):
```sh
./build.sh          # -> build/VMTraversalFix.asi + VMTraversalFix.ini
```
(Debian/Ubuntu: `sudo apt install g++-mingw-w64-x86-64`.) Every push is also built by GitHub Actions; the result is attached to the workflow run.

**Visual Studio (x64 Native Tools prompt)** - not tested yet:
```bat
cl /O2 /EHsc /std:c++17 /LD src\VMTraversalFix.cpp /Fe:VMTraversalFix.asi
```

## Repository layout
- `src/VMTraversalFix.cpp` - full source of the ASI plugin.
- `config/VMTraversalFix.ini` - default settings (the mod also creates it on first launch).
- No game files and no third-party binaries are included (get the ASI loader from its own page).

## License
MIT, see [LICENSE](LICENSE). Valor Mortis belongs to its developers; this is an unofficial fan mod.

## Credits
- Ultimate ASI Loader by ThirteenAG (MIT license), required, not included.
- Thanks to the SCSKiller and Ultra+ authors.
