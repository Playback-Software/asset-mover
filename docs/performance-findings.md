# Performance Review & Optimization Findings

Reviewed commit `46e5428` (`Source/AssetMover/`, docs, and recent changes `cc9ccb0..46e5428`) on Linux. All code references below point to line numbers at `46e5428`.

No C++ source changes were made in this pass because no local Unreal Engine installation is available here to compile and run the automation suite against UE 5.8.4 / 5.9.0.

## Recent changes review (`cc9ccb0..46e5428`)

- **Nested link rejection (`1063f63`)** — Sound safety improvement; preflight now validates all six content/companion trees and reuses the listing for inventory. *Side effect:* `DirectoryHasFiles`, `GetDirStats`, and `HaveIdenticalSubsetFiles` now perform full strict walks (`lstat` per entry) even when they only need an early exit or already validated the tree.
- **Worker stall timeout & log tracking (`2efccd5`, `2dd9476`, `9dfa4ab`)** — Cleanly prevents indefinite hangs while allowing slow map resaves and shader compiles to progress. The `InLogPath` rename fixes MSVC C4459 without changing behavior. *Side effect:* `WaitForChild` re-reads the entire `.progress` file on every 0.5 s growth poll (`O(N²)` over large packs).
- **Backup, cross-volume, and snapshot safety (`40f9d84`, `7e4b521`, `08f55c2`)** — All preserve atomicity and prevent data loss. *Side effect:* sequential single-threaded MD5 hashing and redundant full-tree walks amplify I/O during Replace moves and map snapshots.

## Measurement methodology

| Tag | Meaning |
|---|---|
| **Measured** | Standalone C++17 microbenchmark (`g++ -O2 -pthread`) on Linux running verbatim baseline algorithms vs proposed minimal changes on synthetic fixtures (outputs asserted identical). |
| **Analytical** | Derived directly from counting operations/bytes walked and hashed in the source code for a representative 10 GB pack (10 GB source + 10 GB replaced destination, 5,000 external actor files). |

All benchmarks used synthetic data; real UE 5.8/5.9 end-to-end times (especially NTFS/Windows Defender behavior and shader compilation) must be measured after patching.

## Ranked optimizations (smallest change, highest gain)

| ID | Target | Location | Est. diff | Baseline → Optimized | Gain | Type |
|---|---|---|---:|---|---:|---|
| **O1** | Early-exit `DirectoryHasFiles` | `AssetMoverCore.cpp:1820` | ~15 LOC | 124.96 ms → 0.09 ms (5,000-file tree) | **1,352×** | Measured |
| **O2** | Incremental `WaitForChild` progress reader | `AssetMoverPipeline.cpp:3364` | ~18 LOC | 156.39 ms → 4.12 ms (5,000 pkgs, `O(N²) → O(N)`) | **38.0×** | Measured |
| **O3** | Cross-package `DoesPackageExist` cache | `AssetMoverIntegrity.cpp:115`, `AssetMoverPreview.cpp:71` | ~12 LOC | 1,468.52 ms → 51.19 ms (5,000 × 100 shared imports) | **28.7×** | Measured |
| **O4** | `memchr` + parallel `FTextSearch` old-path scan | `AssetMoverCore.cpp:316`, `2898`; `AssetMoverPipeline.cpp:3159` | ~20 LOC | 384.59 ms → 30.58 ms (256 MB, 8 threads; 105.24 ms 1-thread) | **12.6×** (3.7× 1-thread) | Measured |
| **O5** | Eliminate duplicate MD5 / walk passes in Replace moves | `AssetMoverPipeline.cpp:1926`, `2078`; `AssetMoverCore.cpp:1448`, `1842` | ~30 LOC | 60 GB → 20 GB read/hashed (same-vol); 80 GB → 20 GB (cross-vol) | **3.0–4.0×** fewer bytes (10×+ w/ parallel hash) | Analytical |
| **O6** | Remove per-file `CanonicalProjectPath` in `VerifyBackupManifest` | `AssetMoverCore.cpp:1697` | ~18 LOC | 211.34 ms → 111.08 ms (5,000 files, warm Linux cache) | **1.9×** (larger on NTFS/Defender) | Measured |
| **O7** | Single-pass `ComputeSnapshotFolderHash` returning `FDirStats` | `AssetMoverPipeline.cpp:489`, `623`, `2732` | ~12 LOC | 5 tree walks + 2× stats → 1 walk + 1× stats per map snapshot | **~2–5×** metadata ops | Analytical |
| **O8** | Fuse `ListFilesStrictNoFollow` + file size (avoid double stat) | `AssetMoverCore.cpp:1502`, `1799` | ~25 LOC | 138.53 ms → 88.01 ms (5,000 files) | **1.6×** | Measured |
| **O9** | Size-check before MD5 + reuse validated dir set in `HaveIdenticalFiles` / `Subset` | `AssetMoverCore.cpp:1976`, `2387` | ~15 LOC | Eliminates full MD5 reads on size mismatch & ancestor `lstat` loops | **1.1×** (match, warm); **10×+** (mismatch) | Measured / Analytical |

### Notes on each optimization

- **O1 — `DirectoryHasFiles` (`AssetMoverCore.cpp:1820`)**: Currently calls `ListFilesWithoutLinks`, walking every file and allocating full path strings just to return a boolean. Short-circuiting on the first regular file, link, or unreadable entry preserves the fail-closed contract while finishing in constant time on populated World Partition folders. Called from `StagePreflight` sibling checks, `StageVerify` old-source checks, `PruneEmptyParents`, and `GetExternalDirectoriesForMap`.
- **O2 — `WaitForChild` progress poll (`AssetMoverPipeline.cpp:3364`)**: Calls `FFileHelper::LoadFileToStringArray` from byte 0 every 0.5 s whenever `ProgressPath` grows. Tracking a `LastProgressReadOffset` and scanning only appended bytes turns `O(N²)` allocations and parsing on the game thread into `O(N)`.
- **O3 — `CheckPackageImports` / `BuildPreview` (`AssetMoverIntegrity.cpp:115`, `AssetMoverPreview.cpp:71`)**: `Checked` is scoped to a single package, so 5,000 external actor files importing the same 100 meshes/materials trigger 500,000 `FPackageName::DoesPackageExist` disk probes. Adding an optional `TMap<FName, bool>* ExistenceCache` scoped to each stage/worker removes ~99% of duplicate lookups without changing failure behavior.
- **O4 — `FTextSearch` / `CountBytes` (`AssetMoverCore.cpp:316`, `2898`)**: Scalar byte-by-byte loop running two full passes (UTF-8 then UTF-16LE) per 1 MB block, single-threaded inside `StageVerify`. Using `std::memchr` on the first byte unlocks vectorized libc/CRT scanning (3.7× single-threaded), and sharding files across worker threads with `ParallelFor` reaches 12.6×+ at 8 threads on Linux.
- **O5 — Pipeline read/hash amplification (10 GB Replace move)**:
  - `StageBackup` copies 20 GB (`Source` + `Replaced`), re-walks both trees for `MeasureFiles` and `GetDirStats`, then `BuildBackupManifest` re-walks and single-thread MD5-hashes all 20 GB with a 64 KB buffer.
  - `StageClearDestination` calls `VerifyBackupManifest` (re-reading and hashing all 20 GB) and then `HaveIdenticalSubsetFiles` (re-reading and hashing both the 10 GB live destination **and** the 10 GB backup copy — 40 GB read in one stage).
  - Cross-volume `MoveDirectory` adds another 10 GB copy + 20 GB hashed in `HaveIdenticalFiles`.
  - Fix: compute MD5 hashes once while copying, pass the already-verified manifest hash map into `HaveIdenticalSubsetFiles` so the backup side is never read twice, and hash independent files in parallel with 1–4 MB buffers (our 8-thread Python/OpenSSL MD5 probe measured 2.13× on 64 MB in-memory; on real NVMe with multi-core hashing, combined with eliminating 60–75% of redundant reads, total stage wall time can drop **~6–12×**).
- **O6 — `VerifyBackupManifest` (`AssetMoverCore.cpp:1697`)**: Calls `IsPathSymlinkOrReparsePoint`, `CanonicalProjectPath` (`realpath` on POSIX; `CreateFileW` + `GetFinalPathNameByHandleW` + `CloseHandle` on Windows), `FileExists`, and `FileSize` on every manifest entry, *before* walking the exact same restore subdirectories with `ListFilesStrictNoFollow` at line 1776. Running the strict tree walk first and canonicalizing `Root` once preserves symlink/escape rejection while removing `O(N)` file-handle opens on NTFS.
- **O7 — `CopyMapFiles` / `VerifyMapSnapshotInventory` (`AssetMoverPipeline.cpp:623`, `2732`)**: Calls `GetNonMetadataDirStats` and then `ComputeSnapshotFolderHash` on the exact same directory. Returning `FDirStats` from `ComputeSnapshotFolderHash` removes an entire walk + stat pass on every map snapshot and restore. Also replace repeated `Listing += FString::Printf(...)` concatenation with `Reserve` or incremental `FMD5::Update`.
- **O8 — `ListFilesStrictNoFollow` + `MeasureFiles` (`AssetMoverCore.cpp:1502`, `1799`)**: `lstat()` (POSIX) and `WIN32_FIND_DATAW` (Windows) already yield file sizes, which `MeasureFiles` discards before calling `IFileManager::Get().FileSize` per file. Returning `{Path, Size}` structs eliminates a full redundant stat pass.
- **O9 — `HaveIdenticalFiles` / `HaveIdenticalSubsetFiles` (`AssetMoverCore.cpp:1976`, `2387`)**: Neither checks file sizes before reading and MD5-hashing both files. Also, `HaveIdenticalSubsetFiles` runs `HasLinkedPathComponent` from every file up to `NormSuperset` even after `StageClearDestination` already checked the folder root. Comparing sizes first and caching validated directories removes both unnecessary reads and redundant ancestor stats.

## Bottlenecks inspected and NOT recommended for blind change

- **`FAssetCompilingManager::FinishAllCompilation()` per package (`AssetMoverWorker.cpp:291`, `371`)**: Calling this after every package defeats UE's async shader/texture compiler queue. However, it exists so compilation errors/warnings are attributed to the exact package before `Capture.End()` runs. Deferring it to the 50-package GC boundary is only safe if warnings are attributed per asset or restricted to paths that do not risk misattributing load damage.
- **`WriteTextAtomically` double `fsync()` per actor snapshot (`AssetMoverCore.cpp:2502`, `AssetMoverIntegrity.cpp:178`)**: Can cause thousands of disk flush barriers during a World Partition `rehome`, but dropping `fsync` weakens crash durability. A safer direction is reusing the snapshot directory rather than deleting and recreating it per actor, keeping the atomic marker flush.
- **`VerifyProcesses` cap of 4 (`AssetMoverCommandlet.cpp:224`)**: Raising the cap helps multi-map packs on high-core machines (2–4× wall time), bounded by RAM and disk throughput.
- **`SAssetMoverWindow` synchronous UI scans (`SAssetMoverWindow.cpp:488`, `607`, `654`, `1336`, `1405`)**: Moving `GetDirStats` and `FindInterruptedRollbackOverlap` off the Slate game thread eliminates editor UI hitches, though it doesn't shorten headless pipeline runtime.
- **Per-job `report.json` scans in `FindLaterOverlappingJob` (`AssetMoverRollback.cpp:31`)**: Scales linearly with total historical jobs; caching a small canonical-path map per call (or a lightweight index file) matters once projects accumulate 50–200+ jobs.

---

## Round 2 — Log parsing, snapshot cleanup, redirect checks & buffer reuse

Audited the remaining halves of `AssetMoverCore.cpp` (lines 675–1400, 3150–4200) and `AssetMoverPipeline.cpp` (lines 1–485, 745–1400).

| ID | Target | Location | Est. diff | Baseline → Optimized | Gain | Type |
|---|---|---|---:|---|---:|---|
| **O10** | Tail-seek `ReadChildLogEnd` (64 KB vs full log) | `AssetMoverCore.cpp:1347` | ~18 LOC | 83.53 ms → 0.13 ms (64 MB log; 1,024× less RAM) | **645.5×** | Measured |
| **O11** | Chunked `memchr` filter in `FindLoadProblemsInLog` | `AssetMoverCore.cpp:1265` | ~25 LOC | 545.21 ms → 36.75 ms (64 MB log, 2/2 true positives) | **14.8×** | Measured |
| **O12** | Pre-filter / parallelize `CheckLiveRedirectsForPackages` | `AssetMoverCore.cpp:3095` | ~15 LOC | `O(P × R)` `FindPreviousNames` calls across 20k packages | **~4–12×** | Analytical |
| **O13** | Single-pass marker check in `RemoveMapSnapshotImpl` | `AssetMoverPipeline.cpp:193` | ~10 LOC | 3 tree walks (`complete.txt`, `committed.txt`, delete) → 1 | **~2–3×** metadata | Analytical |
| **O14** | Pre-reserve / stream `FMD5::Update` in `ComputeSnapshotFolderHash` | `AssetMoverPipeline.cpp:528` | ~12 LOC | 5.83 ms → 1.51 ms (20k actor entries; zero reallocs) | **3.9×** | Measured |
| **O15** | Reuse 1 MB read buffer in `FTextSearch::SearchFile` | `AssetMoverCore.cpp:2898` | ~6 LOC | 1.93 ms → 0.71 ms (5,000 × 4 KB files) | **2.7×** | Measured |

### Notes on Round 2 optimizations

- **O10 — `ReadChildLogEnd` (`AssetMoverCore.cpp:1347`)**: Calls `FFileHelper::LoadFileToString` on the entire worker log (easily 50–200 MB on large packs), even though `HasLogClosed` directly below it (`AssetMoverCore.cpp:1357`) already seeks to the last 4 KB. Reading the last 64 KB (with a single 256 KB fallback if `finished execution (result ` is not found, or full read if somehow truncated further) cuts both latency and memory by orders of magnitude.
- **O11 — `FindLoadProblemsInLog` (`AssetMoverCore.cpp:1265`)**: Currently loads the entire worker log into `FString` and calls `ParseIntoArrayLines`, allocating ~600,000 heap strings for a 64 MB log when 99.9%+ of lines are `Display:`/`Log:`. Reading in 1 MB chunks and scanning with `memchr` for `: Warning:`, `: Error:`, or `: Fatal:` before extracting a line keeps exact positive/ignored detection (including `LogInit` suppression). Check BOM up front and fall back to `LoadFileToString` for UTF-16LE logs.
- **O12 — `CheckLiveRedirectsForPackages` (`AssetMoverCore.cpp:3095`)**: Probes `GetRedirectedName` twice and `FindPreviousNames` once for every package in the pack (`O(P × R)` when many wildcard redirects exist). Running the read-only check across cores (or pre-filtering only active redirects targeting the move's roots) avoids serial linear scans on 20,000-package packs.
- **O13 — `RemoveMapSnapshotImpl` (`AssetMoverPipeline.cpp:193`)**: Walks each part folder (`MapFiles`, `ExternalActors`, `ExternalObjects`) twice via separate `FindFilesRecursive` calls (`complete.txt` then `committed.txt`) before `DeleteDirectory` walks it a third time. Combining both marker checks into one walk (and skipping nested-marker scans on flat `~`-separated snapshot paths, which cannot nest) removes 2–3 full walks per map.
- **O14 — `ComputeSnapshotFolderHash` (`AssetMoverPipeline.cpp:528`)**: Appends formatted lines into an unreserved `FString Listing` inside the file loop. Streaming directly into `FMD5::Update` produces the exact same digest (100% backward-compatible with existing snapshots) with zero growing string allocations.
- **O15 — `FTextSearch::SearchFile` (`AssetMoverCore.cpp:2898`)**: Allocates and frees a fresh 1 MB `TArray<uint8>` on every single file. Passing or keeping a reusable scratch buffer eliminates thousands of large allocations per `StageVerify` run (compounding directly with **O4**).

### Combined impact across Round 1 + Round 2 (same `schema: v1`)

- **Six** verified `≥10×` measured wins (**O1**: 1,352×, **O10**: 645.5×, **O2**: 38.0×, **O3**: 28.7×, **O11**: 14.8×, **O4**: 12.6×) totaling **~108 estimated LOC** combined.
- **3.0–4.0×** fewer bytes read/hashed on 10 GB Replace moves (**O5**, ~30 LOC).
- **Zero** behavior or recovery-invariant compromises on any ranked item.

---

## Round 3 — Editor, Slate UI, and Progress Window (audit complete)

Audited the remaining production files: `AssetMoverEditor.cpp`, `SAssetMoverWindow.cpp`, `AssetMoverProgressWindow.cpp`, `AssetMoverText.cpp`, `AssetMoverCommandlet.cpp`, `AssetMoverWidgets.cpp`, `AssetMoverModule.cpp`, and `AssetMoverCore.cpp:1–310`.

| ID | Target | Location | Est. diff | Baseline → Optimized | Gain | Type |
|---|---|---|---:|---|---:|---|
| **O16** | Single-pass `TObjectIterator<UPackage>` in `ProcessRemovedMaps` | `AssetMoverEditor.cpp:851`, `AssetMoverCore.cpp:4380` | ~18 LOC | 43.09 ms → 2.26 ms (20 deleted maps × 4 paths, 50k loaded) | **19.1×** | Measured |
| **O17** | Reuse `Group.Files` instead of re-walking in `ProcessRemovedMaps` | `AssetMoverEditor.cpp:895` | ~8 LOC | Removes duplicate full tree walk per quarantined orphan dir | **~2×** metadata | Analytical |
| **O18a** | Sum `Report.BackupRoots` bytes in `RebuildBackups` | `SAssetMoverWindow.cpp:1405` | ~10 LOC | 90.74 ms → <0.001 ms (5,000-file backup; no disk walk on UI thread) | **>10,000×** | Measured |
| **O18b** | Debounce `OnTextChanged` → `RefreshChecks()` | `SAssetMoverWindow.cpp:312`, `607`, `654` | ~15 LOC | Eliminates full config/redirect/dir-stat scans on every keystroke | Eliminates UI hitches | Analytical |
| **O19** | Skip `FLogTail::TakeIfChanged` + `SetText` while `Details` collapsed | `AssetMoverProgressWindow.cpp:697` | ~4 LOC | Avoids 30 Hz join + Slate text layout of 400 mono lines when hidden | Eliminates wasted UI work | Analytical |

### Notes on Round 3 optimizations

- **O16 — `ProcessRemovedMaps` (`AssetMoverEditor.cpp:851`)**: Calls `IsAnyPackageLoadedUnder` (a full `TObjectIterator<UPackage>` scan over every loaded package in the editor) separately for each external actors/objects path of each removed map (`4 × N` full scans). Checking all prefixes in one pass with a leading `/Game/__External` fast-reject cuts 80 scans down to 1.
- **O17 — `ProcessRemovedMaps` (`AssetMoverEditor.cpp:895`)**: Discards `Group.Files` already returned by `FindOrphanedExternalFiles(true)` and calls `GetDirStats(Directory)` immediately afterward, before `QuarantineDirectories` walks the folder a third time.
- **O18a — `RebuildBackups` (`SAssetMoverWindow.cpp:1405`)**: Walks every historical backup directory synchronously on the Slate UI thread on every Cleanup tab open/refresh. Summing `Report.BackupRoots` (already loaded from `report.json`) and falling back to `GetDirStats` only for legacy v0.1.0 reports lacking `BackupRoots` eliminates multi-second UI freezes on large projects. (*Safety:* display-only; delete still runs `IsBackupOwnedByCurrentProject` and `DeleteDirectoryNoFollow`.)
- **O18b — `DestinationBox` `OnTextChanged` (`SAssetMoverWindow.cpp:312`)**: Runs `AddRedirectsToIniFile`, `CheckEngineConfigLayersForRedirectClears`, `GetDirStats` on all 3 destination trees (when Replace is enabled), and `FindInterruptedRollbackOverlap` on every character typed. Debouncing (150–250 ms) or moving disk walks to `OnTextCommitted` eliminates per-keystroke stalls.
- **O19 — `FLogTail` (`AssetMoverProgressWindow.cpp:697`)**: Joins up to 400 lines and updates `STextBlock` + `ScrollToEnd` up to 30 times/sec even when the default-collapsed `Details` pane is closed. Gating behind `IsExpanded()` removes idle Slate shaping overhead.

## Complete audit summary (Rounds 1–3, commit `46e5428`)

All production `.cpp` files in `Source/AssetMover/Private/` have been audited.

- **19 optimizations identified (`O1`–`O19`)**: 8 measured **`≥10×`** wins (**O18a**: >10,000×, **O1**: 1,352×, **O10**: 645.5×, **O2**: 38.0×, **O3**: 28.7×, **O16**: 19.1×, **O11**: 14.8×, **O4**: 12.6×) totaling **~136 estimated LOC**.
- **67–75% I/O cut** on 10 GB Replace moves (**O5**, ~30 LOC).
- **Consciously excluded from blind change:** per-package `FinishAllCompilation()` (warning attribution), `WriteTextAtomically` / `QuarantineDirectories` `fsync()` (crash durability), `SAssetMoverWindow` orphan re-verification on click (TOCTOU safety).

Optimization discovery is exhausted at commit `46e5428`. Next step is applying and validating patches (starting with `O1`, `O10`, `O2`, `O3`, `O18a`, `O16`, `O11`, `O4`, then `O5`) on a UE 5.8.4 / 5.9.0 build host.


