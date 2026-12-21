# Local texture preparation and pipeline warm-up

These tools work with the player's existing prepared files. They never fetch or distribute game content. Use the app and backend sources from the same revision.

## Pick a cache

| Game | Parameter | Available packs |
| --- | --- | --- |
| Pokémon Legends Z-A | `za` | Main. The optional Rust bridge runs on the PC. |
| Tears of the Kingdom | `totk` | Main, including TexToGo, and extra embedded textures. |
| Ocarina of Time | `oot` | Main and terrain. Terrain uses lossless storage compression. |
| Mario Kart World | `mkw` | Main, extra and terrain. |
| Kirby Star Allies | `ksa` | Main. |
| Samurai Warriors 5 | `sw5` | The normal build already prepares and installs its own validated texture pack. |

A cache moves supported BC decoding and ETC2 encoding off the phone. The renderer keeps its live path for missing, unsupported or invalid slices. Texture caches do not remove scene geometry, lighting or memory bandwidth costs. A stationary frame counter is inadequate for evaluating playability.

## Run from the project root

Use the local `nativegames-tools:1` image, all six backend source trees, the pinned upstream and the corresponding game's prepared image. In a matching packaged build use `nx2h.exe` in place of `python nx2h.py`. Containers run locally with networking disabled.

```powershell
python nx2h.py textures --game mkw --part all
python nx2h.py textures --game mkw --part extra --sample 20
python nx2h.py textures --game mkw --part extra --prepare --workers 6
python nx2h.py textures --game mkw --part extra --verify
python nx2h.py textures --game mkw --part extra --send
```

- Without an action, the command lists local status. The default selection is `main`. Use `extra`, `terrain` or `all` where applicable. Each pack is processed separately. A sample processes a small batch, including any work already queued, then removes it without publishing.
- By default the command uses the configured backend's prepared image. To select a prepared folder explicitly, use `--source` with a folder containing `romfs.bin` and `index.json`. The upstream option `--upstream` must point at the pinned checkout.
- Large packs need tens of GiB of free workspace during preparation. Keep the output and its JSON receipt together under the local work folder in `texture-cache/<version namespace>/`. A new build stops if an output already exists.
- Start the installed title once, then exit the game before sending. The tool checks for a unique device, a unique matching installation and the expected version namespace. It stages the file privately, compares a full SHA-256 digest on the device and only then sends a completion marker. At first cache use, the app checks the old and new headers and validates the complete index before switching. If interrupted after the data arrived, repeat the command to finish sending the marker.
- For an update, keep the previous pack and receipt in a separate local folder. Build the new pack and supply `--previous <old-file>` with `--send` for that one part. The old file must match the existing device file byte for byte. Allow space for both copies. A different or unfinished staging file is never overwritten. Keep saves and existing app data in place.
- Disable the prepared texture option in the renderer settings to return to live conversion. This preserves local files.

For Z-A only, install a 64-bit MSVC Rust toolchain with C++ build tools, then prepare the locked open-source dependencies once.

```powershell
cargo fetch --locked --manifest-path backends/SW5/native-harmonyos/tools/texture_cache/onepack/Cargo.toml
python nx2h.py textures --game za --sample 16
```

The bridge is built with `--locked --offline` in temporary storage. Rust is optional for a regular game build.

## On-device texture reuse in Tears of the Kingdom

Starting in 0.5.3, a texture can take over an idle BC or ASTC 8×6 image when the pool, layout, format and contents match. Images in use, modified by the GPU or awaiting write-back are excluded. The default 32 MiB limit can grow temporarily to 64 MiB during repeated reuse and eviction. Idle images expire. Memory pressure clears the idle list.

The renderer still checks PC-prepared packs first. It can decode large BC4 and BC5 misses in parallel over whole block rows. It skips persistent writes for the changing 5120×5120 BC4 atlas. If less than 4 MiB remains in the original 96 MiB cache, a separate file can hold up to 4 MiB of small slices of at most 256 KiB each. Both files stay in private app storage. No manual cleanup or upload is needed.

## Shader review

The desktop review page and `nx2h shaders` use directory metadata. They never read or upload the contents of shader requests. A candidate is a name absent from the selected revision's extension list and local loose pairs. A packed seed might already cover it. When no extension list exists the tool reports counts only. Timestamps help triage new candidates but do not prove missing coverage.

```powershell
python nx2h.py shaders --json
python nx2h.py shaders --save-baseline
python nx2h.py shaders --game oot
python nx2h.py shaders --clear-baseline
```

An explicit baseline stores local salted tags scoped to device, application and revision. Scans never replace it. Clearing it leaves the phone unchanged. Summaries omit raw names, request data, signed package identifiers and device addresses. Keep caches, shader requests, saves, game icons, game data and builds private.

### Resuming local warm-up

Each game records successful pipeline creations during play. When the game moves to the background, HarmonyOS asks the cache thread to save asynchronously. An immediate process kill can interrupt the last write.

Automatic warm-up keeps one matching list per driver cache, up to about 12.4 MiB. On restart, the renderer validates the list, progress marker and driver cache and checks that the original pipeline keys still occur in order. Higher use counts and newly appended keys retain completed work within the current scheduling budget. New keys count only after successful creation. Damaged files, incompatible caches or reordered keys can require new work. Explicit lists retain their existing validation rules.

Local warm-up also covers a first draw that needs an exact state recorded before startup. If the driver requests another compilation and no ready pipeline is available, the draw waits, even for a known state outside the startup budget. This protects one-time draws such as menu backgrounds. New screen states can still compile asynchronously. The complete drawing mode waits for new pipelines as well.

Mario Kart World selects up to 4,096 entries for automatic warm-up. The driver cache persists across launches, but each process needs its own pipeline objects. Background workers handle unfinished work and rebuild up to 1,024 completed entries from this selection. A valid local history can prioritize up to 256 recent entries. The remaining places go to pipelines built at least twice, ranked by build count. Rebuilding a completed entry never increases the completion count. Explicit lists and disabled warm-up keep their previous behavior.

After more than 1,024 distinct pipeline requests during play, the game saves the last 256 distinct first requests. This helps a short menu visit preserve the previous race. Speculative background builds alone do not qualify. The order file is at most 1,068 bytes. It cannot mark unfinished work complete or enlarge the warm-up list. Compare startup and race entry times separately.

In Pokémon Legends Z-A and Ocarina of Time, complete drawing mode recreates the selected pipeline objects in the background. Automatic warm-up selects up to 768 and 2,048 entries respectively. Explicit lists retain their original behavior. The first draw can still wait if its pipeline is not ready.

Forest dialogue in Ocarina of Time also uses a whole-pool virtual mapping. Native storage for this class of mapping is allocated on a full mapping request, capped at 320 MiB in total. The tested scene requested 305 MiB. This allocation is separate from the on-disk warm-up list.

Kirby Star Allies and Tears of the Kingdom rebuild previously completed pipeline objects from the current automatic selection in both local warm-up and complete drawing modes. The budgets are 768 and 1,024 entries respectively. This adds work at startup. Manual lists and disabled warm-up retain their original behavior.

Within that 1,024-entry selection, Tears of the Kingdom gives priority to up to 768 local pipelines requested during play. A speculative background build alone earns no priority. The remaining entries follow the existing selection rules. A short visit to the menu retains unused entries from a previous session where possible. New scenes may still need compilation.

The `.first-use` file beside the local list holds up to 3,116 bytes of indices and validation data. A repeated or out-of-range index, truncated file or changed key invalidates the entire hint. It cannot award completion bits or change the underlying cache validation. Developers can set `TOTK_OHOS_PSO_ORDER=0` to disable reading and writing these hints during comparisons.

## Draw dependencies and empty textures

In all six games, a draw that can write a buffer, storage image or transform feedback result waits for its pipeline when necessary. A later draw may depend on that data even if the first draw has no visible output. Treating all storage image bindings as possible writes can add a delay on first use.

Empty 1D textures and 1D arrays use matching placeholder images. Samurai Warriors 5 keeps the original fallback total. The `[texture-fallback]` line separates missing objects, non-3D images in 3D slots and other view failures. The counts include repeated bindings of the same resource.

## HarmonyOS pool initialization

All six backends copy the original data into each newly backed pool. For a cached import, the renderer uses the same dma-buf for initialization and the guest mapping. It brackets the initial CPU write with DMA_BUF_IOCTL_SYNC start and end operations before installing that mapping. If mapping or synchronization fails, the renderer retains the original data and retries with an exported buffer. This happens once per mapping.

In a separate on-device check, the CPU wrote a known pattern to 4 MiB and the GPU replaced it. The test checked the result immediately and again 14 presents later. On the tested phone, old CPU values reappeared in all 12 rounds with the former path. Explicit dma-buf synchronization preserved both the initial CPU data and the subsequent GPU writes in all 12 rounds. The exported buffer also passed all 12 rounds. This test covers initialization. Intermittent geometry errors still need scene-level verification.

## Checking gameplay

Where supported, local pipeline warm-up reuses previously encountered, reconstructible states. A new area can still create pipelines. Compare first visits with repeat visits and test long sessions. Measure running, racing and combat with actual game presents. Exclude stationary screens, menus and animation interpolation from gameplay claims. Review long frames, skipped draws and visual correctness in addition to averages.

The additional host regression checks run on Linux with GCC, Python and zlib development files via `python3 -I -B tests/native/run.py`. They use synthetic inputs.
