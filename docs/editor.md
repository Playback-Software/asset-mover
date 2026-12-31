# Using Asset Mover in the editor

## The Asset Mover tab

Open it with **Tools > Asset Mover**, by right-clicking a folder in the Content Browser and choosing **Move Safely (Editor Closed)...**, or with the console command `AssetMover.Open [Move|History|Cleanup] [folder or job id]`.

![The Move page, with its checks and what happens next](move-tab.webp)

### Move

The folder, its size, the destination, the options (back up first, reopen the editor, replace an existing folder, show the progress window), and the checks.

The checks are the same ones the run makes before it touches anything, done ahead of time so problems show up while the editor is still open:

- the destination is free
- a map named like the folder does not share its actor folder
- the backup fits on disk
- the old path can be redirected
- no other editor is open
- no other move is running
- the destination's name works on the platforms you check ([Portability](settings.md))
- the free space covers the backup and the reserve ([Minimum Free Space GB](settings.md))

Each check says what is fine and what is in the way, and offers the fix where there is one (replace an older copy of the same pack, pick another name). **Check again** reruns them.

### Review update

When **Replace the existing folder** is on, a **Review update** section compares the new pack with the copy it replaces, without changing anything. It lists files at the destination that someone changed since the last move recorded it (**locally modified**, **added** and **deleted**; unknown when no move recorded that destination), and, with **Also compare exported objects and project references**, the objects the new version removes, renames or reclassifies and the project packages that still import them. Packages are never merged; the old copy stays in the backup. If [Local Changes](settings.md) is set to Block, changed files also appear in **Checks** as a problem.

### History

Every move, newest first, with its status. Selecting one shows one sentence about what happened, what state the project is in if it did not finish, what to look at (for example "16 actors won't appear in Castle_Demo", with the list behind **Show list**), and each step with its result. From here:

- **Close editor and resume** carries on a move that stopped, failed or was interrupted, from the step it stopped at.
- **Restore from backup...** puts the pack back as it was before the move, using the [rollback](recovery.md#rollback). The files at the new path are parked in the job's `rollback/Previous` folder (not deleted), the backup is copied back, only the redirects this move added are removed, and folders the move created that are now empty are removed. Anything you saved since the move that points at the new path will need fixing. A rollback that stops part way can be finished the same way.
- **Preview restore** shows what Restore from backup would do (backup checks, newer jobs, files set aside and put back, redirects, project assets that would lose a package) and changes nothing.
- **Retry failed assets** closes the editor and redoes only what failed: packages left as they were, actor files that were not rewritten, and the checks that found problems.
- **Failed actors** lists the actors that did not load or save, by map. **Retry actors in this map** redoes that map's failed actor files; tick some and choose **Retry selected findings** to redo only those. Findings you do not select stay on record.
- **Open report**, **Open job folder** and **Open backup folder**.

### Cleanup

- Actor files left behind by maps that no longer exist, with **Quarantine**.
- Folders in quarantine, with **Put back** and **Delete...**.
- Backups, with **Delete...** once their move is finished.

## The progress window

![The progress window during a move](progress-window.webp)

While the editor is closed, a window shows the steps on the left and the current one on the right: what it is doing, the file it is on, overall progress and the time so far. **Details** shows the log.

- **Stop after this step** lets the current step finish, then stops. Nothing is left half done, and the move can be resumed from History.
- While workers run, the window shows what each is doing (packages advancing, only the log growing, or idle, and how long ago), and **Open worker log** opens the log of the one that has run longest. This is information only; it never changes a timeout.
- Closing the window asks first. **Hide the window** lets the move carry on without it; the work never depends on the window.
- At the end the window shows the result and what to look at, then **Open the editor** (after a clean move it opens by itself after 10 seconds), **Resume** or **Restore from backup** if it did not finish, and the report.

The editor closes only once the window is on screen. If the window cannot open (no display, no graphics driver), the editor starts the move with a console window instead. Turn the window off in **Editor Preferences > Plugins > Asset Mover > Show Progress Window** to always get the console; each move can also switch it on the Move page.

## Background helpers

- When a new top-level folder appears under `/Game` (for example a pack the launcher just added), a notice offers to move it. **Move...** opens the Move page with the folder filled in; **Keep it here** stops the offer for that folder.
- After a map is deleted or moved, actor files the editor left behind for it are moved to `Saved/AssetMover/Quarantine`.

Both can be turned off in [Settings](settings.md).
