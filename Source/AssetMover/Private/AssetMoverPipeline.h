#pragma once

#include "CoreMinimal.h"
#include "AssetMoverCore.h"
#include "AssetMoverTypes.h"

namespace AssetMover
{
	/**
	 * Removes one map's snapshot files and its snapshot folder, keeping a nested map's own snapshot below it. Links are never
	 * followed. Returns false with a reason when something other than a nested snapshot is left behind.
	 */
	bool RemoveMapSnapshot(const FString& SnapshotDir, const FString& SnapshotsRoot, FString& OutError);

	/**
	 * Makes BackupRoot this job's backup folder before anything is deleted or copied into it. The folder holds
	 * asset-mover-backup.txt naming the job and the project; it is created atomically, so two projects that share a backup
	 * directory and a job id cannot both claim it. Refuses a linked folder, a folder with another job's or project's marker, an
	 * empty or unreadable marker, and an existing folder without a marker that holds anything besides OS metadata (such as a
	 * v0.1.0 backup, which is never written into). bAdoptUnmarkedFolder accepts that last case when the caller knows the folder
	 * is the job's own interrupted backup from a version that wrote no marker.
	 */
	bool ClaimBackupFolder(const FString& BackupRoot, const FString& JobId, const FString& ProjectIdentity, FString& OutError, bool bAdoptUnmarkedFolder = false);

	/**
	 * True when Directory is, or lies inside, a folder the editor scans for assets: a mounted content root, the project's
	 * Content folder, or the Content folder of any discovered plugin (enabled or not).
	 */
	bool IsInsideAnyContentRoot(const FString& Directory);

	/**
	 * Checks a map snapshot against the file= and folder= lines of its complete.txt marker: each file's size (and MD5 when
	 * recorded) and each folder's file count, bytes and (when recorded) aggregate MD5. False with a reason when a line is
	 * unreadable or anything changed.
	 */
	bool VerifyMapSnapshotInventory(const FString& SnapshotDir, const FString& MarkerText, FString& OutError);

	/**
	 * The aggregate MD5 (32 lower-case hex digits) recorded on a snapshot marker's folder= line: the MD5 of the UTF-8 text with
	 * one line "<relative path>|<size>|<file MD5, lower-case hex>\n" per file under Directory, OS metadata files left out,
	 * relative paths with forward slashes, sorted by case-sensitive ordinal comparison. Links are never followed: false when
	 * the folder is missing, holds a symbolic link, reparse point or unreadable entry, or a file cannot be hashed.
	 */
	bool ComputeSnapshotFolderHash(const FString& Directory, FString& OutHash);
}

struct FAssetMoverRunOptions
{
	bool bIgnoreRunningEditors = false;
	bool bRetry = false;
	bool bRollback = false;
	bool bPreview = false;
	int32 VerifyProcesses = 2;
	int32 WorkerStallMinutes = 30;
	TArray<FString> RetryPackages;
	TArray<AssetMover::FRedirectPair> BatchRedirects;

	/** With -Preview: also compare the retained packages' exported objects and the project's imports of them. */
	bool bDeepCompare = false;
	/** What a Replace does about files changed at the destination since the last move (-LocalChanges=). */
	EAssetMoverLocalChangesPolicy LocalChanges = EAssetMoverLocalChangesPolicy::Warn;
	/** Which platforms' file naming rules projected paths are checked against, and the path length budget (-Portability=). */
	EAssetMoverPortabilityTarget Portability = EAssetMoverPortabilityTarget::Native;
	int32 PathLengthBudget = 240;
	bool bStrictPathLength = false;
	/** Preflight checks that the files a move changes can be written (-CheckWriteAccess, -SourceControl=). */
	bool bCheckWriteAccess = false;
	EAssetMoverSourceControlMode SourceControl = EAssetMoverSourceControlMode::Off;
	/** Compare each World Partition map's actor GUIDs before and after the move (-VerifyActorIdentity). */
	bool bVerifyActorIdentity = false;
	/** Free space to leave on every volume the job writes to, in gigabytes (MinimumFreeSpaceGB). */
	int32 MinimumFreeSpaceGB = 10;
	/** -Resume=<JobId> -RetryActorsFor=<map>: redo the actor files of one map, optionally just the ones named (-RetryActorsFile=). */
	FString RetryActorsMap;
	TArray<FString> RetryActors;
	bool bRetryActors = false;

	/** Which new switches were given explicitly on this run's command line (so Resume keeps the job's saved policy otherwise). */
	bool bLocalChangesSet = false;
	bool bPortabilitySet = false;
	bool bPathLengthBudgetSet = false;
	bool bStrictPathLengthSet = false;
	bool bCheckWriteAccessSet = false;
	bool bSourceControlSet = false;
	bool bMinimumFreeSpaceGBSet = false;
	bool bVerifyActorIdentitySet = false;
};

namespace AssetMover
{
	/** Records the effective new run options on a job so a later Resume keeps the same policy. */
	void SaveOptionsToJob(const FAssetMoverRunOptions& Options, FAssetMoverJob& InOutJob);

	/** Applies options previously saved on a job to InOutOptions, keeping any switch the caller set explicitly. */
	void ApplySavedOptionsFromJob(const FAssetMoverJob& Job, FAssetMoverRunOptions& InOutOptions);

	/**
	 * -PreviewRollback=<JobId>: what Restore from backup would do, read only. Writes the preview to
	 * Saved/AssetMover/RollbackPreviews/<JobId>, never to the job's own folder. Returns 0 when it produced a preview, 1 when it could not
	 * (the preview says separately whether a rollback would proceed).
	 */
	int32 RunRollbackPreview(const FString& JobId, const FAssetMoverRunOptions& Options, FAssetMoverRollbackPreview* OutPreview = nullptr);

	/** True when a preview written to OutputDir stays out of every job's folder under JobsDirectory. */
	bool IsPreviewOutputSeparate(const FString& OutputDir, const FString& JobsDirectory);
}

/** What the person watching a run chose when it ended. */
enum class EAssetMoverFollowUp : uint8
{
	/** Nothing more; reopen the editor if the job asked for it. */
	None,
	/** Run the job again from where it stopped. */
	Resume,
	/** Put the pack back from the job's backup. */
	Restore,
};

/**
 * Something that watches a run, such as the progress window. Every call comes from the game thread. A run without an
 * observer behaves exactly as before: headless, with its progress in the log and in progress.json.
 */
class IAssetMoverRunObserver
{
public:
	virtual ~IAssetMoverRunObserver() = default;

	/** Called many times a second while the run waits on a worker or on file work, so a window stays responsive. */
	virtual void Tick() {}

	virtual void OnProgress(const FAssetMoverProgress& Progress) {}

	/** The report changed (a stage started or finished). */
	virtual void OnReport(const FAssetMoverReport& Report) {}

	/** The person asked to stop after the current step. Checked between steps; a running worker is never killed. */
	virtual bool IsStopRequested() const { return false; }

	/** The run is over. Blocks until the person is done looking, and returns what they chose. */
	virtual EAssetMoverFollowUp OnFinished(const FAssetMoverReport& Report) { return EAssetMoverFollowUp::None; }
};

/**
 * Runs one move job headlessly, inside the -run=AssetMover commandlet, with the editor closed:
 *
 *   WaitForEditor -> Preflight -> Backup -> ClearDestination -> Move -> Redirect
 *   -> ResaveAssets -> RehomeActors -> ResaveMaps -> Verify
 *
 * Child processes isolate package operations. The job checkpoints stage results and retains snapshots
 * for operations that need to be restored before continuing.
 */
class FAssetMoverPipeline
{
public:
	/**
	 * Recovery options allow retrying reported or selected packages and rolling back moves that have backups. An
	 * observer, such as the progress window, watches the run; without one it runs headless.
	 */
	FAssetMoverPipeline(const FAssetMoverJob& InJob, const FAssetMoverRunOptions& InOptions, IAssetMoverRunObserver* InObserver = nullptr);

	/** Returns the process exit code: 0 when the job finished (warnings allowed), 1 when it was blocked or failed. */
	int32 Run();
	const FAssetMoverReport& GetReport() const { return Report; }

	/**
	 * Reads this job's report and works out, without writing anything to the job, what a rollback would do. Job.JobId must be set.
	 * False with OutError when the job or its report cannot be read; a rollback that would be refused is a true result whose
	 * OutPreview.Blocker says why.
	 */
	bool PreviewRollback(FAssetMoverRollbackPreview& OutPreview, FString& OutError);

	/** What the person watching chose at the end (None without an observer). */
	EAssetMoverFollowUp GetFollowUp() const { return FollowUp; }
	bool IsUnsafeToRelaunch(FString* OutReason = nullptr) const;
	/** The folder holding a destination map's snapshot: snapshots/<map path with '/' as '~'>, or an earlier version's nested folder. */
	FString GetMapSnapshotDir(const FString& DestinationMapName) const;

private:
	using FStageBody = bool (FAssetMoverPipeline::*)(FString& OutDetail, bool& bOutSkipped);

	bool RunStage(const FString& Name, FStageBody Body, bool bAlwaysRun);
	bool IsStageDone(const FString& Name) const;
	/** Marks in Previous what -Retry runs again. False when there is nothing to retry or retry is blocked (RetryFailureReason says why). */
	bool PrepareRetry(FAssetMoverReport& Previous, bool& bOutBlocked) const;
	mutable FString RetryFailureReason;

	bool PreparePaths(FString& OutError);

	/** Lets the observer draw. Also rewrites progress.json at most twice a second. */
	void Pump();
	/** Copies the live per-worker diagnostics into Progress.Workers (game thread) and tells the observer about them. */
	void RefreshWorkerDiagnostics();
	/** Called from the wait loop of each worker process, possibly from several threads. */
	void UpdateWorkerDiagnostics(const FAssetMoverWorkerDiagnostics& Diagnostics);
	void RemoveWorkerDiagnostics(uint32 ProcessId);
	/** Sets the current step's progress and tells the observer. */
	void SetProgress(int32 Done, int32 Total, const FString& Current, const FString& Message);
	void WriteProgress(bool bForce);
	/** True (and the stop recorded) when the person asked to stop; call between steps. */
	bool ShouldStop(const FString& Before, FString& OutDetail);
	/**
	 * Runs blocking file work. With an observer it runs on a background thread while the game thread keeps pumping, so
	 * the window never waits on the disk and the disk never waits on the window. Work must touch only its own captures.
	 */
	bool RunBlocking(TFunction<bool()> Work);

	bool StageWaitForEditor(FString& OutDetail, bool& bOutSkipped);
	bool StagePreflight(FString& OutDetail, bool& bOutSkipped);
	bool StageBackup(FString& OutDetail, bool& bOutSkipped);
	bool StageClearDestination(FString& OutDetail, bool& bOutSkipped);
	bool StageMove(FString& OutDetail, bool& bOutSkipped);
	bool StageRedirect(FString& OutDetail, bool& bOutSkipped);
	bool StageResaveAssets(FString& OutDetail, bool& bOutSkipped);
	bool StageRehomeActors(FString& OutDetail, bool& bOutSkipped);
	bool StageResaveMaps(FString& OutDetail, bool& bOutSkipped);
	bool StageVerify(FString& OutDetail, bool& bOutSkipped);
	bool StageRollback(FString& OutDetail, bool& bOutSkipped);
	FString FindLaterOverlappingJob() const;
	/** Every job that changed these folders after this one did, in the order the jobs are listed. */
	TArray<FString> FindLaterOverlappingJobs() const;
	/**
	 * The checks a rollback makes before it changes anything (the backup is complete, owned and intact, no newer job or unfinished
	 * rollback overlaps, the configuration can be restored). Read-only; bProbeWrites false skips the one write probe, so a preview
	 * leaves no file behind. bOutNeedsIniWrite is true when the rollback will edit DefaultEngine.ini.
	 */
	enum class ERollbackCheck : uint8 { Passed, Environment, Backup, Ownership, Overlap, Configuration };
	bool ValidateRollbackPreconditions(FString& OutDetail, bool& bOutNeedsIniWrite, bool bProbeWrites, ERollbackCheck* OutFailedCheck = nullptr);
	/** A job id whose rollback started but did not finish, and which touches this job's folders. */
	FString FindOverlappingInterruptedRollback() const;
	bool BuildPreview(FString& OutError);

	// Preflight checks. Each only reads, and adds to Problems (stops the run) or Report.Warnings.
	void CheckPortability(const TMap<FString, TArray<FString>>& Listed, TArray<FString>& Problems);
	void CheckWriteAccess(const TMap<FString, TArray<FString>>& Listed, bool bEditsConfig, TArray<FString>& Problems);
	void CheckLocalChanges(TArray<FString>& Problems);
	void ForecastDiskSpace(const TMap<FString, TArray<FString>>& Listed, TArray<FString>& Problems);
	/** Reads every World Partition map's actors at the source with a read-only worker, before anything moves. False only when a worker could not be stopped. */
	bool CaptureActorInventories(FString& OutDetail);
	/** Reads them again at the destination and compares by GUID. Adds to Report.ActorIdentityResults and Report.VerifyProblems. */
	void VerifyActorIdentity();
	/** Removes a map's committed snapshot, kept until its actor identity check passed. */
	void ReleaseKeptSnapshot(const FString& DestinationMap);
	/** Records the destination's files as the baseline for the next update (after a successful move), or puts the previous one back after a rollback. */
	void RecordBaseline();
	void RestoreBaselineAfterRollback();

	bool BuildInventory(const FString& RootDir, const TArray<FString>& Files, FString& OutError);

	friend class FAssetMoverChildTimeoutTest;
	enum class EChildResult { Failed, Completed, TimedOut };
	EChildResult RunChild(const FString& Label, const FString& Arguments, int32& OutExitCode, FString& OutLogPath,
		FString& OutTimeoutReason, const FString& ProgressPath = FString());
	EChildResult WaitForChild(FProcHandle& Process, uint32 ProcessId, const FString& Label, const FString& ChildLogPath,
		const FString& ProgressPath, double StallSeconds, int32& OutExitCode, FString& OutTimeoutReason);
	bool RunWorker(const FString& Label, const FString& Mode, const TArray<FString>& Packages, FAssetMoverWorkerReport& OutReport,
		const FString& ExtraArguments = FString());

	/**
	 * Runs a worker, then reruns the packages it deferred (loaded as a dependency of a load that logged problems) in fresh
	 * processes until none are left or a pass makes no progress. MapName, when set, is loaded first in every pass.
	 */
	bool RunWorkerPasses(const FString& Label, const FString& Mode, const TArray<FString>& Packages, const FString& MapName, FAssetMoverWorkerReport& OutReport);

	/** Copies a destination map with its actor and object folders into the job's snapshot folder, or back from it. */
	bool CopyMapFiles(const FString& DestinationMapName, bool bToSnapshot, FString& OutError, FString* OutParkedDir = nullptr) const;
	TArray<FString> GetOrderedPackages(bool bMaps, bool bVfx) const;

	bool Finish(const FString& Status);
	void NotifyReport();
	/** Shows the observer the final report and records what the person chose. */
	void ShowFinishedToObserver();
	bool SaveReport();
	void WriteSummary() const;
	void RelaunchEditorIfRequested() const;
	/** For a rollback refused or stopped before it changed anything: the job's report as it was before this run, with the reasons as warnings. */
	bool BuildReportAfterRefusedRollback(FAssetMoverReport& OutKept) const;
	/**
	 * For a v0.1.0 ClearDestination that may have begun (no marker, no stage times): true when the backup holds the old destination
	 * and every file it copied from there is still in place unchanged, so the clear deleted nothing.
	 */
	bool IsLegacyClearUntouched();
	/** True when a folder this job recorded (empty: none) is the folder its path resolves to now, also inside a project moved as a whole. */
	bool IsSameJobFolder(const FString& Recorded, const FString& Now) const;

	FAssetMoverJob Job;
	FAssetMoverReport Report;
	IAssetMoverRunObserver* Observer = nullptr;
	EAssetMoverFollowUp FollowUp = EAssetMoverFollowUp::None;
	FAssetMoverProgress Progress;
	double LastProgressWrite = 0.0;
	bool bStopped = false;
	/** For a rollback: the job's report as it was before this run (bHasReportBeforeRollback), used by BuildReportAfterRefusedRollback. */
	FAssetMoverReport ReportBeforeRollback;
	bool bHasReportBeforeRollback = false;
	/** The stages this run goes through, in order, for progress: the move's, or the rollback's. */
	const TArray<FString>* StageNames = nullptr;
	/** Set while a worker runs, so the wait loop can read how far it got. */
	int32 WorkerTotal = 0;
	FString WorkerMessage;
	FAssetMoverInventory Inventory;
	bool bInventoryLoaded = false;
	FAssetMoverRunOptions Options;
	FCriticalSection WorkerFailureMutex;
	/** Running worker processes by process id, for progress.json. Guarded by DiagnosticsMutex. */
	FCriticalSection DiagnosticsMutex;
	TMap<uint32, FAssetMoverWorkerDiagnostics> LiveWorkers;
	double LastDiagnosticsPush = 0.0;
	TAtomic<bool> bChildStillRunning{false};
	bool bUnsafeToRelaunch = false;
	FString FailureStatus = TEXT("failed");

	FString JobDir;
	FString SourceDir;
	FString DestinationDir;
	FString SourceActorsDir;
	FString SourceObjectsDir;
	FString DestinationActorsDir;
	FString DestinationObjectsDir;
};
