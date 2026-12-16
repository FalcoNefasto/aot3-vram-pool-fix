![AOT3 VRAM Pool Fix](assets/cover.png)

# AOT3 VRAM Pool Fix

**Nexus Mods page:** https://www.nexusmods.com/attackontitan3/mods/84

Reversible, DLL-based VRAM and streaming fix for **Attack on Titan 3 (A.O.T. 3)** on Windows x64.
No game executable is modified: everything runs at runtime through a proxy `XINPUT1_4.dll`
and a small configuration GUI. Tested primarily on an 8 GB RTX 3070; pool sizing and presets
also cover 4 GB to 96 GB cards.

---

## Features

### 1. Automatic and manual streaming pool sizing

The game creates a D3D12 streaming pool based on installed VRAM. The mod hooks the engine
function that builds the pool configuration (call site `0x140b6b7e2 -> 0x140b595c0` in the
tested build) and can lower it safely:

- **`PoolMode=auto`** (default) reads the active GPU's local DXGI memory budget through
  `IDXGIAdapter3::QueryVideoMemoryInfo` when the D3D12 device is created.
  - On the supported 6-10 GiB local-budget band (8 GB cards) it caps the clean 160-unit
    tier at **128 units** (2,008 MiB): about 502 MiB less than clean stock (753 MiB less
    than the 176-unit Stutter-patched tier).
  - On other budgets, or if the query fails, the stock pool is kept unchanged.
  - It never raises the stock pool, and in auto mode the initial heap (48 units) and
    expansion chunk size (16 units) stay at engine stock values.
- **`PoolMode=fixed`** applies manual downward-only caps:
  - `PoolLimitUnits=128` (`48 + 5 * 16`, 2,008 MiB): recommended fixed cap.
  - `PoolLimitUnits=144` (`48 + 6 * 16`, 2,258 MiB): +251 MiB headroom.
  - `PoolLimitUnits=96` (`48 + 3 * 16`, 1,500 MiB): frees more VRAM but can cause
    pop-in or loading hangs on some systems.
  - `PoolLimitUnits=64` (one expansion chunk) hangs during loading on 8 GB cards.
- **`PoolMode=stock`** leaves the engine pool completely untouched.
- Engine units: `bytes = units * 251 * 65536` (one unit is about 15.7 MiB; initial heap
  48 units = 753 MiB, expansion chunk 16 units = 251 MiB).
- Clean stock tiers observed on the tested build: 6 GB = 112 units, 8 GB = 160 units,
  12 GB = 288 units, 16 GB+ = 384 units.

The configuration GUI includes a **GPU VRAM dropdown** with commercial capacities
(1, 2, 3, 4, 6, 8, 10, 11, 12, 16, 20, 24, 32, 40, 48, 64, 80, 96 GB, plus `Not set`).
Selecting a VRAM value updates the recommended pool fields below it:

| GPU VRAM class | Recommended pool mode | `PoolLimitUnits` shown | Notes |
|---|---|---|---|
| 4 GB and below | Auto | 64 | Auto keeps the low stock pool; 64 is an optional Fixed cap after checking `limitUnits` in the log |
| 6 GB | Auto | 112 | Auto keeps the stock 112-unit tier |
| 8 GB | Auto | 128 | Auto caps clean stock 160 -> 128 units (2,008 MiB) |
| 10-11 GB | Auto | 160 | Check `limitUnits` in the log; 160 is an optional trim cap |
| 12 GB | Auto | 256 | Auto keeps stock 288; 256 is an optional lower cap |
| 16 GB | Auto | 320 | Auto keeps stock 384; 320 is an optional lower cap |
| 20 GB and above | Auto | 384 | Auto keeps the top stock 384-unit tier; no cap needed |

The VRAM selection is stored only as a GUI helper to remember the recommendation
(`GpuVramGB`); automatic pool sizing still queries the real GPU budget at runtime.

### 2. D3D12 heap residency priority

Raises `D3D12_RESIDENCY_PRIORITY` for selected heaps when the game creates them. Enabled by
default with `Mode=high_large` and `Priority=high`:

- **`Mode`**: which heaps are affected:
  - `high_large` (default): `DEFAULT` heaps sized between `MinHeapMB` and `MaxHeapMB`.
  - `high_stream`: `DEFAULT` heaps whose size is within 1 MiB of the first streaming heap.
  - `high_default`: all `DEFAULT` heaps.
  - `high_all`: every heap type.
  - `log`: logging only, no priority changes.
- **`Priority`**: `high` (recommended), `maximum` (more aggressive), `normal`,
  `low`, `minimum` (mostly for diagnostics/testing).
- **`MinHeapMB` / `MaxHeapMB`**: heap size range in MiB (16-65536, defaults 192 / 4096;
  `MinHeapMB` must not exceed `MaxHeapMB`).
- **`ForcePriority`** (experimental, default false): overrides priority requests made by the
  game itself; intended for testing only.

### 3. `UploadBoundsGuard` (default on)

Self-contained bounds check on the graphics upload copy call site
(`AOT3.exe+0x1443891 -> 0xCF5460`). It validates the record count against destination
capacity and checks the span returned by `BeginWrite` before copying. Invalid or oversized
uploads are skipped instead of risking a crash. Do not install another mod that hooks the
same call site.

### 4. `StreamingFenceYield` (default on)

Replaces the streaming worker callback pointer (`AOT3.exe+0xB6B98D -> 0xB6CC60`). When the
same pending type-3 upload fence persists across worker polls, it waits 1 ms with a
high-resolution waitable timer instead of busy-spinning. The original worker behavior is
otherwise preserved. Do not install another mod that hooks the same worker.

### 5. `LoaderPriorityBoost` (default on)

OS-level loader boost without modifying the engine binary:

- Raises eligible below-normal `AppDefaultResourceLoader` and `KIDSTS[s1:ResourceLoad]*`
  threads to normal during startup (130 s, extendable to 150 s) and load bursts
  (22 s, up to 50 s, 15 s cooldown).
- Rescans every second during bursts to catch newly spawned loader threads.
- Requests 1 ms timer resolution only when `Sleep(1)` is coarse (~4 ms average).
- Restores thread priorities and timer resolution when idle.

### 6. Experimental fixes (opt-in, default off)

These are exposed in the GUI as checkboxes so each user can decide; they remain off by
default unless testing:

- **`WorkerThreadUnlock`** (unstable performance experiment): signature-checked in-memory
  patches to ResourceLoad, PsoLoad, ProceduralInit, MeshletReqload and TaskScheduler caps
  (8 patches; 75% -> 93%). May increase CPU load; on one test system it caused corrupted
  geometry and broad performance loss, while a later run showed no artifacts. Not proven
  safe; keep off unless deliberately testing.
- **`ElideEmptyCopySignals`** (minor performance experiment): hooks the D3D12 COPY queue so
  fences are completed directly on the CPU when no GPU work is pending, skipping redundant
  `Signal()` calls.
- **`UploadBatchSubmit`** (performance experiment, unproven safety): coalesces consecutive
  upload opcode-0 commands with strictly increasing fence values into one
  `ExecuteCommandLists(N)` + one `Signal(final value)`. Separate D3D12 execution calls
  guarantee earlier work finishes before later calls; a combined call may allow overlap and
  changes Copy-queue state-decay boundaries, so keep disabled unless testing.
- **`VideoReleaseGuard`** (crash workaround, no speed gain): hooks
  `MFCreateSourceReaderFromByteStream` and guards the `mfmkvsrcsnk.dll+0x8F78` COM release
  helper against freed pointers after exact signature verification. Valid releases are
  unchanged; invalid ones are skipped and logged. It has not been validated against a live
  crash and could keep COM/video objects alive; keep off unless testing.
- **`LodDistanceScale`** (default 1.0 = off): experimental engine LOD distance multiplier
  (0.5-2.0). Values above 1.0 are intended to keep higher-detail models farther away;
  below 1.0 bring detail closer. Not independently verified; local testing showed no clear
  pop-in improvement, and it may cost CPU/VRAM or cause stutter. Requires restart.

### 7. Diagnostics and telemetry

- Logs pool configuration, D3D12 resource/heap creation, `MakeResident`, `Evict`,
  `SetResidencyPriority` and hook installation to `AOT3VRAMFix.log` in the game folder.
- **5-second telemetry** (`Telemetry=true`): deltas for fence waits, PSO creation, placed
  and committed resources, `Evict`, `MakeResident`, `ExecuteCommandLists`, `Signal` calls,
  elided signals, heap creation, upload guard copies/skips, loader boost state, batch
  stats, and video guard calls/skips.
- **Load-window summary**: at the end of each startup/load burst the log reports duration,
  average/max disk read MiB/s, loader CPU %, busy samples and the same counter deltas.
- **Call-site counters** for `ExecuteCommandLists` and `Signal` during load bursts.
- **Measured fence wait time** with QueryPerformanceCounter:
  - `fenceWaitMs` / `fenceWaitMaxCallMs` for the 1 ms streaming yield wait;
  - `uploadFenceWaits` / `uploadFenceWaitMs` / `uploadFenceWaitMaxCallMs` for the blocking
    upload-context fence wait (`0xB8B870` via its vtable slot).
- **`StreamTrace`** (default false): bounded trace of up to 16,384 compact records for
  streaming heap creation, placed resources in streaming heaps and `MakeResident`/`Evict`.
  It does not trace reserved/tiled resources. For troubleshooting only.
- Logging controls: `LogSetPriority`, `LogCreate`, `LogResources`, `LogFlush`.

### 8. Configuration GUI with embedded settings

- `AOT3VRAMFix.exe` is a single WinForms executable (.NET Framework 4.8, included with
  Windows 10/11) that edits a fixed **4096-byte configuration block embedded at the end of
  `XINPUT1_4.dll`** (PE overlay ignored by the Windows loader).
- Block format: magic `AOT3CFG1`, version, payload length, CRC32, then UTF-8 `key=value`
  lines. Unknown/corrupt blocks fall back to safe defaults (including `PoolMode=auto`) and
  log a warning; the GUI refuses to overwrite a DLL without a valid block.
- Saving uses a temporary sibling file and atomic `File.Replace`, validates all fields
  first, and refuses while `AOT3.exe` is running. A `Restore defaults` button resets fields.
- The GUI is split into tabs: **Pool VRAM**, **Residency Priority**, **Recommended Fixes**,
  **Experimental Fixes**, **Diagnostics and Logging**. A legacy `AOT3VRAMFix.ini` is offered
  once for import and removed after a successful save.
- No INI file or registry key is needed for normal use: only `XINPUT1_4.dll` and
  `AOT3VRAMFix.exe` live in the game folder (plus the generated log).

### 9. Reversible and build-safe

- `AOT3.exe` is never modified on disk.
- Pool/config hooks verify the supported build (`AOT3.exe` size and SHA-256) and exact
  call-site signatures; unsupported builds skip the affected hooks with a log line.
- All hooks are runtime-only; delete the two mod files to remove the mod completely.
- Complete XInput1_4 forwarding (named exports and ordinals 100-104) is preserved.

---

## Screenshots

### Pool VRAM

![Pool VRAM tab](assets/gui/01-pool-vram.png)

Selecting a GPU VRAM value updates the recommended pool fields and the info table below.

### Residency Priority

![Residency Priority tab](assets/gui/02-residency-priority.png)

### Recommended Fixes

![Recommended Fixes tab](assets/gui/03-recommended-fixes.png)

### Experimental Fixes

![Experimental Fixes tab](assets/gui/04-experimental-fixes.png)

### Diagnostics and Logging

![Diagnostics and Logging tab](assets/gui/05-diagnostics-logging.png)

### Recommended PoolLimitUnits table

![Recommended PoolLimitUnits dialog](assets/gui/06-recommended-info.png)

---

## Installation

1. Close the game.
2. Extract `XINPUT1_4.dll` and `AOT3VRAMFix.exe` next to `AOT3.exe` in the game folder
   (the folder that contains `AOT3.exe` and `asset\`).
3. Double-click `AOT3VRAMFix.exe`, choose your GPU VRAM from the dropdown, review the
   options (the defaults already use automatic VRAM sizing and the recommended fixes) and
   click **Save**. Settings are stored inside `XINPUT1_4.dll`; no INI file is needed. Close
   the game before saving if you edit the settings later.
4. Launch the game normally. `AOT3VRAMFix.log` is created in the game folder.

If a legacy `AOT3VRAMFix.ini` is present on first launch, the GUI offers to import its
values and removes it after a successful save.

**Use only this mod with AOT3.exe.** Remove Stutter Reduction's `dinput8.dll`,
StreamingBudget plugins and any other DLL/plugin that hooks the game. They patch the same
engine paths and can conflict.

## Uninstall

Delete `XINPUT1_4.dll`, `AOT3VRAMFix.exe` and (optionally) `AOT3VRAMFix.log` from the game
folder. Nothing else is changed.

## Requirements and compatibility

- Windows x64, Attack on Titan 3 / A.O.T. 3.
- Tested on Steam build 26917873 (`AOT3.exe` SHA-256
  `7025ED923EE5561D4102F3BCB33739039347076D05E8F7625DA41D4D374FEE13`).
- The proxy DLL has no extra runtime requirement. The GUI requires .NET Framework 4.8
  (included with Windows 10 and 11).
- Online compatibility has not been tested.
- The DLL and GUI exe are unsigned. If antivirus flags them, build from source with the
  included `build.cmd`, MinGW-w64 and .NET Framework 4.8 `csc.exe`.

---

## Configuration keys

All keys are shown and explained in the GUI tabs. Boolean values accept `true`/`false`.

| Key | Default | Description |
|---|---|---|
| `GpuVramGB` | `0` | GUI helper: selected GPU VRAM from the fixed commercial capacity dropdown (0 = not set). Drives the recommended preset and info table only; Auto still queries the real GPU budget at runtime |
| `PoolMode` | `auto` | `auto` = runtime DXGI budget cap (stock outside the supported 6-10 GiB band or on query failure); `fixed` = manual downward-only caps; `stock` = leave engine pool untouched |
| `PoolInitialUnits` | `0` | Fixed mode only: lower initial heap units if above this value (0 = keep stock 48) |
| `PoolChunkUnits` | `0` | Fixed mode only: lower expansion chunk units if above this value (0 = keep stock 16) |
| `PoolLimitUnits` | `128` | Fixed mode only: pool limit in engine units, capped downwards only (0 = stock; tested 96/112/128/144) |
| `Enabled` | `true` | Master switch for heap residency priority |
| `Mode` | `high_large` | Residency priority filter: `log`, `high_stream`, `high_large`, `high_default`, `high_all` |
| `Priority` | `high` | Residency priority value: `high`, `maximum`, `normal`, `low`, `minimum` |
| `MinHeapMB` / `MaxHeapMB` | `192` / `4096` | Heap size range in MiB that receives priority (16-65536; MinHeapMB <= MaxHeapMB) |
| `ForcePriority` | `false` | Experimental: override priority requests made by the game itself |
| `UploadBoundsGuard` | `true` | Bounds-check the graphics upload copy call site (`0x1443891 -> 0xCF5460`) |
| `StreamingFenceYield` | `true` | Replace streaming worker callback; 1 ms high-resolution wait while the same type-3 fence stays pending |
| `LoaderPriorityBoost` | `true` | Temporary loader-thread priority boost and conditional 1 ms timer resolution during load bursts |
| `WorkerThreadUnlock` | `false` | Experimental unstable thread-cap patches (ResourceLoad, PsoLoad, ProceduralInit, MeshletReqload, TaskScheduler 75% -> 93%); keep off unless testing |
| `ElideEmptyCopySignals` | `false` | Experimental minor optimization: skip some redundant COPY-queue `Signal()` calls when no GPU work is pending |
| `UploadBatchSubmit` | `false` | Experimental: coalesce consecutive upload submits into one `ExecuteCommandLists(N)` + `Signal`; D3D12 ordering caveat; keep off unless testing |
| `VideoReleaseGuard` | `false` | Experimental crash workaround for `mfmkvsrcsnk.dll+0x8F78` COM release; not speed-related; keep off unless testing |
| `LodDistanceScale` | `1.0` | Experimental LOD distance multiplier 0.5-2.0 (1.0 = off); requires restart |
| `Telemetry` | `true` | 5-second telemetry lines plus fence wait timing fields |
| `StreamTrace` | `false` | Bounded opt-in diagnostic trace (max 16,384 records) |
| `LogSetPriority` | `true` | Log `MakeResident` / `Evict` / `SetResidencyPriority` calls |
| `LogCreate` | `true` | Log `CreateHeap` calls with backtraces |
| `LogResources` | `false` | Verbose logging of committed/placed resources (large log) |
| `LogFlush` | `true` | Flush the log after every line |
| `MaxStreamChunks` | `-1` | Leave `-1`; limiting/blocking expansion heaps can crash or hang loading |

---

## GPU presets by VRAM class

These are conservative starter presets, not per-card benchmarks. All classes keep
`WorkerThreadUnlock=false` by default and `LodDistanceScale=1.0`.

| VRAM class | Examples | Pool recommendation | Notes |
|---|---|---|---|
| 4 GB | GTX 1050 Ti / 1650, RX 6400 / 6500 XT, RX 5500 XT 4GB | `Auto`; optional Fixed 64 | Auto keeps the low stock pool; check log before lowering |
| 6 GB | GTX 1060 6GB, GTX 1660 / 1660 Super / Ti, RTX 2060 6GB, RX 5600 XT | `Auto` (112 units) | Auto keeps the stock 112-unit tier |
| 8 GB | RTX 2060 Super/2070/3050/3060 Ti/3070, RTX 4060/4060 Ti, RX 5700 XT, RX 6600/7600 | `Auto` caps 160 -> 128 | Optional Fixed 144 or Stock; 96 may cause loading hangs |
| 10-11 GB | RTX 3080 10GB, GTX 1080 Ti, RTX 2080 Ti, RX 6700 10GB | `Auto`; optional Fixed 160 | Check `PoolConfig` in the log for selected `limitUnits` |
| 12 GB | RTX 2060 12GB, RTX 3060 12GB, RTX 4070/4070 Super/4070 Ti, RTX 5070, RX 6700 XT/6750 XT/7700 XT | `Auto` (288 units); optional Fixed 256 | Lower cap frees headroom at some pop-in risk |
| 16 GB | RTX 4060 Ti 16GB, RTX 4070 Ti Super, RTX 4080/4080 Super, RTX 5070 Ti/5080, RX 7800 XT, RX 9070/9070 XT | `Auto` (384 units); optional Fixed 320 or 288 | Auto leaves the top stock tier untouched |
| 20-32 GB | RTX 3090/3090 Ti/4090/5090, RX 7900 XT/XTX | `Auto` (384 units) | No cap needed |
| 40-96 GB | RTX/Workstation cards with 40, 48, 64, 80 or 96 GB | `Auto` (384 units) | No cap needed |

Standalone `ElideEmptyCopySignals` can be enabled for every class if desired; it remains an
opt-in experiment. On the RTX 3070 test system `WorkerThreadUnlock=true` caused corrupted
geometry and broad performance loss in one A/B test, so keep it off unless testing.

---

## Measured results

Test system: RTX 3070 8 GB, Ryzen 7 7700, 32 GB RAM, Windows 11, 2560x1080 windowed,
in-game 144 FPS cap.

| Configuration | Dedicated VRAM (game process) | Total GPU memory |
|---|---|---|
| Stock pool with Stutter Reduction installed (176 units) | 6.2 GB | 7.6 GB |
| `PoolMode=fixed`, `PoolLimitUnits=128` | 5.5 GB | 7.0 GB |
| `PoolMode=fixed`, `PoolLimitUnits=96` | 5.0 GB | 6.5 GB |
| `PoolMode=auto` (RTX 3070, 3-minute mission) | 5.75 GB | 7.56 GB |

The 176-unit stock row was recorded with Stutter Reduction's `dinput8.dll` installed; that
DLL raises the 8 GB tier from 160 to 176 units (+251 MiB). Without it, the same build logs
clean stock `limitUnits=160` and auto/fixed 128 logs `cap limitUnits 160 -> 128`. The 128
unit pool is identical either way.

On the RTX 3070, auto mode read a local GPU budget of 7,249 MiB and selected 128 units. In a
3-minute stationary mission scene `AOT3.exe` averaged 5.75 GB dedicated VRAM and 1.96 GB
shared GPU memory, with 189.5 FPS average (min 135.8, max 203.0).

Fence wait timing measurements on the same system showed that loading transitions are
dominated by GPU upload/fence backpressure: during a ~22 s loading burst the streaming
worker spent ~17.3 s waiting on pending upload fences (77.6% of the window) while the copy
queue processed ~75k `ExecuteCommandLists` and ~103k `Signal` calls; the blocking
upload-context fence wait (`0xB8B870`) was negligible (~0.56 ms over ~20k calls). Further
safe micro-optimization of that wait was therefore not pursued.

## Important: system pagefile

AOT3 commits about 16.7 GB of private memory while running. On systems with a small fixed
pagefile (for example 8 GB on 32 GB RAM), the commit limit can be reached and cause
desktop/DWM crashes. This mod does not modify the pagefile. Setting drive C: to
16384-32768 MB is strongly recommended when playing AOT3 on 32 GB systems.

---

## Troubleshooting

- **16 GB cards (RTX 5070 Ti, RTX 4080, etc.)**: `Auto` keeps the stock 384-unit pool. For a
  manual cap choose Fixed with `PoolLimitUnits=320` or `288` (or use the GUI VRAM dropdown,
  which selects 16 GB and fills 320).
- **Hang or stutter on loading**: in `AOT3VRAMFix.exe` choose Fixed and set `PoolLimitUnits=144`
  (or Stock for the full stock pool).
- **Pop-in or loading hangs with an older config**: update to the current version (Auto
  selects 128 on 8 GB cards); if you still use fixed 96, raise `PoolLimitUnits` to 128 or 144.
- **Corrupted geometry or broad performance regression**: disable `WorkerThreadUnlock` in
  the Experimental Fixes tab and restart. Keep it off unless doing a controlled test.
- **VRAM slowly reaches 16 GB after hours of play**: this is engine-side growth beyond the
  streaming pool; a lower fixed cap can give temporary headroom but cannot reclaim leaked
  memory. Restart between long sessions.
- **Slow terrain/building loading**: the mod reduces VRAM pressure and boosts loader threads
  during load bursts, but terrain/building streaming also depends on the engine asset
  pipeline, CPU/disk and GPU upload work; it is not guaranteed to fix very slow streaming.
- **4 GB cards**: Auto leaves the stock pool unchanged. To try a smaller pool, check
  `PoolConfig:` in `AOT3VRAMFix.log`, choose Fixed and set `PoolLimitUnits` below the
  reported `limitUnits` (for example 64 or 72), or choose Stock with `Mode=high_large`.
- **Want stock behavior**: choose `PoolMode=stock`, `Mode=log` and `LodDistanceScale=1.0`.
- **Game does not start or controller issues**: delete `XINPUT1_4.dll` from the game folder;
  the game will load the system XInput DLL again.
- **Stutter Reduction compatibility**: use only one mod at a time. Remove `dinput8.dll`,
  StreamingBudget plugins and other hook DLLs before using this mod.
- **In-game VRAM meter**: the "GPU Memory" figure in the game's graphics options is
  unreliable (it can increase on its own); use Windows GPU Process Memory counters or
  `nvidia-smi` to measure real usage.

---

## Technical notes

- The game statically imports `XINPUT1_4.dll` (ordinals 2 and 3), so placing the proxy DLL
  next to `AOT3.exe` loads it at process start, before the D3D12 device is created.
- The plugin patches the game's IAT entry for `sl.interposer.dll!D3D12CreateDevice`, then
  patches slots 27/28/29/34/35/46 of the returned device vtable (`CreateCommittedResource`,
  `CreateHeap`, `CreatePlacedResource`, `MakeResident`, `Evict`, `SetResidencyPriority`).
- The pool configuration is intercepted by patching the relative call at `AOT3.exe+0xb6b7e2`
  to a relay stub near the module, which jumps to `Hook_PoolConfig`. The original function
  `0xb595c0` is still called; the hook only edits the configuration struct it produces.
- `UploadBoundsGuard` hooks the call site at `0x1443891 -> 0xCF5460` and validates upload
  count/capacity and returned write span before copying.
- `StreamingFenceYield` replaces the streaming worker callback pointer at `0xB6B98D`
  (original worker `0xB6CC60`) using a high-resolution waitable timer.
- `UploadBatchSubmit` swaps entry 0 of the engine command-stream handler table at
  `AOT3.exe+0x3CB6DB0` after checking thunk `0xBAD030` and wrapper slot `0x3CB5FC0 -> 0xB8BAC0`.
- `VideoReleaseGuard` hooks `MFReadWrite.dll!MFCreateSourceReaderFromByteStream` and, once
  `mfmkvsrcsnk.dll` is loaded, verifies the 39-byte COM release helper at RVA `0x8F78`
  before replacing it with a `VirtualQuery`-validated release hook.
- The embedded config block is located at the last 4096 bytes of `XINPUT1_4.dll`:
  8-byte magic `AOT3CFG1`, `uint32` version, `uint32` payload length, CRC32, 4 reserved
  zero bytes, then UTF-8 `key=value` lines padded with NUL. `build.cmd` appends the default
  block with `pack_config.cpp`.
- Supported build guard: `AOT3.exe` size 68,943,792 bytes and SHA-256
  `7025ED923EE5561D4102F3BCB33739039347076D05E8F7625DA41D4D374FEE13`; unknown builds skip
  the supported-site hooks safely.
- Measured allocation breakdown on the 8 GB configuration with Stutter Reduction installed
  (176-unit streaming pool; base/HQ): 3,785 MB of DEFAULT heaps (2,761 MB streaming pool +
  4x 256 MB buffer/texture heaps), plus about 2.0 GB committed VRAM resources. The in-game
  G1T textures placed in the 256 MB heaps were only about 450 MB; recompressing texture
  files would not reduce VRAM usage.

## Building

MinGW-w64 x86_64 (g++ 13) and .NET Framework 4.8 (`csc.exe`, included with Windows 10/11)
are required. Run `build.cmd`; it builds `XINPUT1_4.dll`, appends the default embedded
configuration block with `pack_config.cpp`, and compiles `AOT3VRAMFix.exe` from
`gui\AOT3VRAMFix.cs`.

## License

MIT - see `LICENSE`.
