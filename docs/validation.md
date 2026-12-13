# Validation

What has been tested for this revision, and what has not.

## Linux (UE 5.8.4)

- **Builds:** BuildPlugin with `-StrictIncludes` and a unity build, both with no warnings, and the 26 automation tests.
- **Pipeline:** editor close and relaunch, CLI moves and replacement rollback, a cross-volume Niagara move, project-plugin content, and a regular map and a World Partition map with external actor and object files.
- **Move and rollback of a 0.2.0 release build:** a pack with a material, material instance, mesh, Blueprint, a regular map and a World Partition map with 6 actor files. After the rollback every content file and `DefaultEngine.ini` (which ended in a blank line) were byte-identical to before the move.
- **Recovery:** a missing dependency, an interrupted map resave, and selected asset and map retries.
- **Preview and batch:** references to removed packages, and pausing and resuming on warnings.
- **Editor GUI, end to end:** the Move page checks, Close editor and move, the progress window's countdown and editor relaunch, Stop after this step, Resume and Restore from the window, and Restore from History.

## Windows (UE 5.8.4, MSVC 14.44)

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
