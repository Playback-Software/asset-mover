# Validation

## Changes since 0.2.0

### Windows builds and worker timeouts

- MSVC rejected the `LogPath` parameter in `WorkerTimeout` because Unreal declares a log category with the same name (C4459). After renaming the parameter, MSVC 14.44 compiled and linked the plugin on UE 5.8.4 (Epic installation, no unity or precompiled headers) and UE 5.9.0 (source build, unity).
- All 30 Windows automation tests passed on each engine, including the worker timeout and initial map load checks. All 31 passed on each engine on Linux. The nested symbolic link test runs only on Unix and macOS.

### Slow workers

- All 31 automation tests passed on Linux with UE 5.8.4 (strict includes, no unity) and UE 5.9.0 (unity, engine built from source). The headless 5.8.4 editor logged SDL initialization warnings.
- Regression tests cover a growing log without a progress file, a worker repeating output after one package start, the initial map load before updating actor files, and invalid command-line limits. The previous build stopped the simulated map resave early and left the initial map load out of the progress file.
- On both engines, mesh moves used the project's 75-minute limit and then a 120-minute command-line override for both saving and verification. The first UE 5.8.4 mesh was read-only. Unreal refused the save, Asset Mover reported the warning, and rollback restored the bytes with write permission. The writable mesh resaved successfully.
- On Linux with UE 5.9.0, a paused map resave hit a one-minute idle limit. The report gave the reason and log path, the process stopped and its snapshot remained. Resume restored the snapshot and retried with the requested 120-minute limit. The test project had ACL disabled, so the normal load checks discarded the resave after a missing compression settings warning. Rollback restored the map and configuration byte for byte.
- With ACL enabled, the same map resave ran for 81 seconds with a 60-second idle limit. The worker wrote its own log between two pauses of 36 and 34 seconds. The resave was kept, verification passed and rollback restored the original bytes.
- These tests use disposable projects and shortened time limits. They do not measure shader compilation times for large packs. The manual move and recovery checks above ran on Linux.

### Nested links and stalled workers

- On Linux, the two new regression tests failed before the fixes. All 30 automation tests passed after the fixes on UE 5.8.4 (strict includes, no unity) and UE 5.9.0 (unity, engine built from source). Test projects were isolated from game content.
- The link test checks a folder that points outside the pack and a directory cycle. The timeout test uses a short limit to check that an idle process stops and that a worker making progress can run longer than the limit.
- On both engines, command-line dry runs and previews identified the exact links in the source, replacement, external actors and external objects. After removing the links, a replacement move and rollback restored the original SHA-256 hashes of both meshes, a text file and `DefaultEngine.ini`.
- On UE 5.9.0, a test build paused a worker immediately after it took a package snapshot and shortened the stall limit to 25 seconds. The stage failed, the child stopped, and the snapshot and original bytes remained intact. With the normal build, Resume succeeded and rollback restored the original file hash.
- The manual checks above ran on Linux. Windows junction handling and macOS remain untested.

### Earlier checks

Checked on Linux with UE 5.8.4 unless otherwise noted. The Windows results below apply to 0.2.0.

- A UE 5.9.0 unity build from source compiled without warnings and passed the original 28 tests.
- The strict build and the unity build compiled without warnings. All 28 automation tests passed twice in the same project with the strict build and once with the unity build. All three runs left `DefaultEngine.ini` unchanged and left no test files or links under `Content` or `Saved/AssetMover`.
- A replacement move and rollback in a Blueprint-only project with `Saved/AssetMover` on a separate volume. The source mesh, a matching `.fbx` test file, the replaced mesh and `DefaultEngine.ini` all matched their original SHA-256 hashes. The files parked during rollback also matched the moved copies.
- A simulated interrupted replacement with `clear-started.txt` and no `report.json`. The command-line resume returned 1 without creating a new report. Checksums for both backups, the source files, job description, markers and project configuration stayed the same.
- Regression tests cover lost checkpoints, a changed destination during cross-volume cleanup, redirect values differing only in case, command-line guards and recovery of a package alongside unrelated files.

## 0.2.0

### Linux (UE 5.8.4)

- **Builds:** BuildPlugin with `-StrictIncludes` and a unity build, both with no warnings, and the 26 automation tests.
- **Pipeline:** editor close and relaunch, CLI moves and replacement rollback, a cross-volume Niagara move, project-plugin content, and a regular map and a World Partition map with external actor and object files.
- **Move and rollback of a 0.2.0 release build:** a pack with a material, material instance, mesh, Blueprint, a regular map and a World Partition map with 6 actor files. After the rollback every content file and `DefaultEngine.ini` (which ended in a blank line) were byte-identical to before the move.
- **Recovery:** a missing dependency, an interrupted map resave, and selected asset and map retries.
- **Preview and batch:** references to removed packages, and pausing and resuming on warnings.
- **Editor GUI, end to end:** the Move page checks, Close editor and move, the progress window's countdown and editor relaunch, Stop after this step, Resume and Restore from the window, and Restore from History.

### Windows (UE 5.8.4, MSVC 14.44)

- **Builds:** BuildPlugin with `-StrictIncludes` and a unity build, both with no warnings, and the 26 automation tests. None of the tests leaves a change in the project's `DefaultEngine.ini`.
- **Move and rollback from the command line** of a pack with a texture, material, material instances, mesh, Blueprint and a map, with a `DefaultEngine.ini` with no `[CoreRedirects]` section (ending with and without a blank line) and with one that already had redirects. Every file and the ini were byte-identical afterwards, and an existing redirect was kept.
- **The `-AfterPid` hand-off** that Resume and Restore in the progress window use: a rollback started with `-AfterPid` waits for that process to exit (a plain process, and an Asset Mover commandlet holding the project lock) and then runs, while one started without it while the lock is held fails at once with "Could not lock this project".
- **`-Gui` runs:** the window opens with no console, shows progress while workers run, asks before closing mid-run, hides on request while the run finishes, reopens the editor after the countdown, and shows a windowed rollback.

## Not yet tested

- On Windows: the editor tab, and clicking the window's Stop, Resume and Restore buttons. The hand-off those buttons start has been tested from the command line.
- The console fallback when no window can open.
- macOS.
- The reported [Windows shutdown hang](stuck-processes.md).
- Advanced World Partition containers.
