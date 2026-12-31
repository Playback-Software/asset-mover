# Processes that finish but never end

On some Windows machines an Unreal process finishes, logs `LogExit: Exiting.` and `Log file closed`, and stays in the process list with an exit code. This has been observed in the editor and in commandlets. The cause of the reported teardown hang remains undetermined.

## What Asset Mover does

Asset Mover does not wait for such a process:

- A child process that has set its exit code or closed its log gets 20 seconds to exit. The job then attempts to end it. A worker that can still write blocks the stage and keeps its snapshot. The parent checks fresh worker reports, map logs, and serialized package data before accepting a result.
- `WaitForEditor` treats the editor that started the job as closed once it has set its exit code, and after 20 seconds ends what is left of it, so nothing it still holds open can block the move.
- Preflight ignores editors that are stuck like this when it checks for running editors, and logs their process ids.

The job's own process can stick the same way after it finishes. A final `status` in `report.json` records the job outcome and lets a script stop waiting for engine teardown.

## Workers that stop making progress

Each worker has its own timer, including during parallel verification. By default it stops after 30 minutes without a package starting or finishing and without its log growing. Loading a map before updating its actors counts as a package. A standalone map resave has only its log to show activity.

A stuck process can keep writing warnings. With log output alone, the worker can run for up to four times the idle limit (two hours by default) from launch or the last package record. Each package start or completion resets both timers. There is no time limit on the whole pack.

For a long, quiet shader build, increase **Worker Stall Minutes** in [Project Settings](settings.md) or pass `-WorkerStallMinutes=120` on the [command line](command-line.md). That allows two hours of silence or up to eight hours with log activity alone. Use the override again if you start a new Resume command. Backup and cross-volume copies run in the parent process and have no timeout. If a drive stalls, check it before trying another run.

While a worker runs, `progress.json` and the progress window show for each worker how long ago it last advanced a package and how long ago its log last grew, and whether it is currently advancing packages, only logging, or idle, next to the limits above ([Command line](command-line.md#results)). The window's **Open worker log** opens the log. These are observations of what the wait loop already measures; they never change a limit, a stop or a relaunch.

On timeout, Asset Mover tries to stop the child, fails the stage and keeps any recovery snapshot. The report names the log to check before you resume. If the child is still running, its process marker stays in place and the editor will not reopen automatically.

## If you run a watchdog

Only end processes whose exit code is already set (`GetExitCodeProcess` is not 259), and end them with that same code. `TerminateProcess(h, 1)` on a finished resave used to make the job put the map back as if the resave had failed.

## Finding the cause

Open a stuck process in Process Explorer (Properties > Threads) and look at the module on the stack of each remaining thread, or take a dump with `procdump -ma <pid>`. Modules loaded into every editor process, such as the Steam SDK (`-nosteam` keeps it out), overlays and antivirus hooks, are the usual suspects.
