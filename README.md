![AOT3 VRAM Pool Fix](assets/cover.png)

# AOT3 VRAM Pool Fix

**Nexus Mods page:** https://www.nexusmods.com/attackontitan3/mods/84

Reversible, DLL-based VRAM fix for **Attack on Titan 3 (A.O.T. 3)** on Windows x64.
No game executable is modified: everything is done at runtime by a proxy XInput DLL
and can be removed by deleting two files. Primarily tested on 8 GB GPUs; the pool
size is configurable and can be used on cards with more VRAM as well.

## What it does

1. **Streaming pool limit override**

   The game pre-allocates a D3D12 streaming pool sized from available VRAM.
   On 8 GB cards it creates a 753 MiB initial heap plus 8 expansion heaps of
   251 MiB each: 2,761 MiB total.

   The plugin hooks the engine function that builds the streaming allocator
   configuration (call site `0x140b6b7e2` -> `0x140b595c0` in the tested build).
   On 8 GB cards the stock pool is 176 units = 2,761 MiB (`48` initial + `8 * 16`
   expansion units). The default `PoolMode=auto` reads the active adapter's local
   DXGI memory budget (via `IDXGIAdapter3::QueryVideoMemoryInfo`) when the D3D12
   device is created. In the supported 6-10 GiB local-budget band (8 GB cards)
   it caps the pool at 128 units = 2,008 MiB, freeing about 753 MiB of VRAM; on
   other budgets or if the query fails, it keeps the stock pool. Auto mode never
   changes the initial heap or expansion chunk size.

   Use `PoolMode=fixed` to apply manual downward-only caps:
   `PoolLimitUnits=128` (`48 + 5 * 16`, 2,008 MiB, ~753 MiB freed),
   `PoolLimitUnits=144` (`48 + 6 * 16`, 2,258 MiB, ~502 MiB freed), or
   `PoolLimitUnits=96` (`48 + 3 * 16`, 1,500 MiB, ~1.26 GB freed but can cause
   pop-in or loading hangs on some systems). `PoolMode=stock` leaves the engine
   pool untouched. Overrides never increase the pool on lower-VRAM cards.

   Units are raw engine values: `bytes = units * 251 * 65536`
   (so the initial heap is 48 units = 753 MiB, each expansion chunk is 16 units
   = 251 MiB, and stock limit 176 = 2,761 MiB). On 4 GB cards the stock values
   are lower; auto mode leaves their stock pool unchanged. To try a smaller
   pool there, check the `PoolConfig:` line in `AOT3VRAMFix.log`, set
   `PoolMode=fixed` and set `PoolLimitUnits` below the reported `limitUnits`
   (for example 64 or 72).

2. **D3D12 heap residency priority (optional)**

   Raises `D3D12_RESIDENCY_PRIORITY` to `HIGH` for `DEFAULT` heaps between
   192 and 4096 MiB when the game creates them (the initial streaming heap,
   its 251 MiB expansion heaps and 256 MiB buffer/texture heaps). Enabled by
   default with `Mode=high_large`; set `Mode=log` to disable.

3. **Diagnostics**

   Logs `CreateHeap`, `CreateCommittedResource`, `CreatePlacedResource`,
   `MakeResident`, `Evict`, `SetResidencyPriority` and the intercepted pool
   configuration to `AOT3VRAMFix.log` in the game folder. Set
   `LogResources=1` for verbose resource allocation logging.

## Measured results

Test system: RTX 3070 8 GB, Ryzen 7 7700, 32 GB RAM, Windows 11,
2560x1080 windowed, in-game 144 FPS cap.

| Configuration | Dedicated VRAM (game process) | Total GPU memory |
|---|---|---|
| Stock pool (176 units) | 6.2 GB | 7.6 GB |
| `PoolMode=fixed`, `PoolLimitUnits=128` | 5.5 GB | 7.0 GB |
| `PoolMode=fixed`, `PoolLimitUnits=96` | 5.0 GB | 6.5 GB |
| `PoolMode=auto` (RTX 3070, 3-minute mission) | 5.75 GB | 7.56 GB |

On the RTX 3070 the auto-mode log reported a local GPU budget of 7,249 MiB
and selected 128 units (`cap limitUnits 176 -> 128`), the same pool
configuration as fixed 128. The auto-mode row is from a 3-minute stationary
mission scene: `AOT3.exe` averaged 5.75 GB dedicated VRAM and 1.96 GB shared
GPU memory, with 189.5 FPS average (min 135.8, max 203.0). Scene-dependent
VRAM values can differ by a few hundred MB between areas.

With the fix, texture quality Medium, DLSS Balanced and frame generation fit
comfortably in 8 GB. Saves loaded and missions were played for extended
sessions without crashes or hangs on the test system.

`PoolLimitUnits=128` is the recommended fixed cap (and the value auto mode
selects on 8 GB cards): it still frees about 753 MiB while avoiding the
loading hangs and pop-in that some users reported with the more aggressive
value 96. `PoolLimitUnits=64` (only one expansion chunk) hangs on the loading
screen on 8 GB cards. If a heavy scene stutters or hangs while loading, raise
`PoolLimitUnits` to 144 in fixed mode, or restore stock with `PoolMode=stock`.

## Important: system pagefile

AOT3 commits about 16.7 GB of private memory while running. On systems with a
small fixed pagefile (for example 8 GB on 32 GB of RAM), the commit limit can
be reached and cause desktop/DWM crashes. This mod does not modify the pagefile.
Setting drive C: to 16384-32768 MB is strongly recommended when playing AOT3 on
32 GB systems.

## Requirements and compatibility

- Windows x64, Attack on Titan 3 / A.O.T. 3.
- Tested on Steam build 26917873 (`AOT3.exe` SHA-256
  `7025ED923EE5561D4102F3BCB33739039347076D05E8F7625DA41D4D374FEE13`).
- The pool hook validates the call-site bytes at runtime and skips itself on
  unknown executables; residency and logging hooks are generic.
- No .NET or extra runtime required.
- Online compatibility has not been tested.
- The proxy DLL forwards the complete XInput1_4 API (named functions and
  ordinals 100-104) to the system `XInput1_4.dll`, so controllers keep working.
- The DLL is unsigned. If antivirus flags it, build it from source with the
  included `build.cmd` / MinGW-w64.

## Installation

1. Close the game.
2. Extract `XINPUT1_4.dll` and `AOT3VRAMFix.ini` next to `AOT3.exe` in the game
   folder (the folder that contains `AOT3.exe` and `asset\`).
3. Launch the game normally. `AOT3VRAMFix.log` is created in the game folder.

## Uninstall

Delete `XINPUT1_4.dll`, `AOT3VRAMFix.ini` and (optionally) `AOT3VRAMFix.log`
from the game folder. Nothing else is changed.

## Configuration (`AOT3VRAMFix.ini`)

| Key | Default | Description |
|---|---|---|
| `Mode` | `high_large` | `log` = diagnostics only; `high_stream` / `high_large` / `high_default` / `high_all` = residency priority filters |
| `Enabled` | `1` | Master switch for residency priority |
| `Priority` | `high` | Residency priority: `high`, `maximum`, `normal`, `low`, `minimum` |
| `MinHeapMB` / `MaxHeapMB` | `192` / `4096` | Size range of heaps that receive high priority |
| `LogSetPriority` | `1` | Log `MakeResident` / `Evict` / `SetResidencyPriority` calls |
| `LogCreate` | `1` | Log `CreateHeap` calls (with backtraces) |
| `LogResources` | `0` | Verbose logging of committed/placed resources (large log) |
| `LogFlush` | `1` | Flush log after every line |
| `ForcePriority` | `0` | Force high priority even for priority calls made by the game |
| `MaxStreamChunks` | `-1` | Leave `-1`; blocking expansion heaps crashes/hangs loading |
| `PoolMode` | `auto` | `auto` = budget-based cap (stock outside the supported band or if the query fails); `fixed` = use manual caps; `stock` = leave engine pool untouched; missing key = legacy `fixed` |
| `PoolInitialUnits` | `0` | Fixed mode only: lower initial heap units if above this value (0 = keep stock 48) |
| `PoolChunkUnits` | `0` | Fixed mode only: lower expansion chunk units if above this value (0 = keep stock 16) |
| `PoolLimitUnits` | `128` | Fixed mode only: pool limit in engine units, capped downwards only (0 = stock; tested 96/112/128/144) |

## Troubleshooting

- **Hang or stutter on loading**: use manual mode with a higher cap:
  `PoolMode=fixed` and `PoolLimitUnits=144`; or use `PoolMode=stock` for the
  full stock pool.
- **Pop-in or loading hangs with an older config**: update to the current
  version (auto mode selects 128 on 8 GB cards); if you still use fixed 96,
  raise `PoolLimitUnits` to 128 or 144.
- **4 GB cards**: auto mode leaves the stock pool unchanged. To try a smaller
  pool, check the `PoolConfig:` line in `AOT3VRAMFix.log`, set `PoolMode=fixed`
  and set `PoolLimitUnits` below the reported `limitUnits` (for example 64 or
  72), or use `PoolMode=stock` with `Mode=high_large`.
- **Want stock behavior**: set `PoolMode=stock` and `Mode=log`.
- **Game does not start or controller issues**: delete `XINPUT1_4.dll` from the
  game folder; the game will load the system XInput DLL again.
- **In-game VRAM meter**: the "GPU Memory" figure shown in the game's graphics
  options is unreliable (it can increase on its own); use Windows GPU Process
  Memory counters or `nvidia-smi` to measure real usage.

## Technical notes

- The game statically imports `XINPUT1_4.dll` (ordinals 2 and 3), so placing the
  proxy DLL next to `AOT3.exe` loads it at process start, before the D3D12
  device is created.
- The plugin patches the game's IAT entry for
  `sl.interposer.dll!D3D12CreateDevice`, then patches slots 27/28/29/34/35/46 of
  the returned device vtable (`CreateCommittedResource`, `CreateHeap`,
  `CreatePlacedResource`, `MakeResident`, `Evict`, `SetResidencyPriority`).
- The pool configuration is intercepted by patching the relative call at
  `AOT3.exe+0xb6b7e2` to a relay stub near the module, which jumps to
  `Hook_PoolConfig`. The original function `0xb595c0` is still called; the hook
  only edits the configuration struct it produces.
- The GPU budget is sampled once in `Hook_D3D12CreateDevice` through
  `IDXGIAdapter3::QueryVideoMemoryInfo(DXGI_MEMORY_SEGMENT_GROUP_LOCAL)` using
  the adapter passed by the game. Pool selection is a one-time decision during
  device/pool initialization; it is not resized while playing.
- Reverse engineering was done with static disassembly (Capstone) and runtime
  stack backtraces logged by an earlier diagnostic build.
- Measured allocation breakdown on the stock 8 GB configuration (base/HQ scene):
  3,785 MB of DEFAULT heaps (2,761 MB streaming pool + 4x 256 MB buffer/texture
  heaps), plus about 2.0 GB of committed VRAM resources (engine buffers and
  render targets). The in-game G1T textures placed in the 256 MB heaps were only
  about 450 MB; recompressing texture files would not reduce VRAM usage.

## Building

MinGW-w64 x86_64 (g++ 13) is required. Run `build.cmd`, or:

```
g++ -shared -O2 -std=c++17 -static-libgcc -static-libstdc++ -o XINPUT1_4.dll aot3_vramfix.cpp XINPUT1_4.def
```

## License

MIT - see `LICENSE`.
