#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.generated.h"

/** What a Replace does when the destination holds files that changed since the last move recorded them (-LocalChanges=). */
UENUM()
enum class EAssetMoverLocalChangesPolicy : uint8
{
	/** Report locally modified, added and deleted files and carry on. */
	Warn,
	/** Refuse to replace a destination whose files changed since the last move. */
	Block,
	/** Do not compare the destination with its recorded baseline. */
	Allow,
};

/** Which platforms' file naming rules the projected paths are checked against (-Portability=). */
UENUM()
enum class EAssetMoverPortabilityTarget : uint8
{
	/** The platform that runs the job. */
	Native,
	Win64,
	Linux,
	/** Windows and Linux. */
	Both,
};

/** How hard preflight looks at source control state (-SourceControl=). It never checks out, locks, reverts or submits anything. */
UENUM()
enum class EAssetMoverSourceControlMode : uint8
{
	Off,
	/** Report what the provider says; unknown state is a warning. */
	Check,
	/** Refuse when a file is locked elsewhere, read-only, or its state cannot be read. */
	Require,
};

/** One move request. Written by the editor or the command line, read by the headless run. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverJob
{
	GENERATED_BODY()

	UPROPERTY()
	FString JobId;

	/** Content path to move, for example /Game/Castle. */
	UPROPERTY()
	FString Source;

	/** New content path, for example /Game/ThirdParty/StylArts_Castle. */
	UPROPERTY()
	FString Destination;

	/** The destination already exists and should be replaced by the source (a pack update). */
	UPROPERTY()
	bool bReplaceExisting = false;

	UPROPERTY()
	bool bBackup = true;

	/** Reopen the editor on this project when the run ends. */
	UPROPERTY()
	bool bRelaunchEditor = false;

	/** Check and inventory only; change nothing. */
	UPROPERTY()
	bool bDryRun = false;

	/** Editor process to wait for before touching any file (0 = none). */
	UPROPERTY()
	int64 WaitForPid = 0;

	UPROPERTY()
	FString RequestedBy;

	UPROPERTY()
	FString CreatedUtc;

	/** Optional switches persisted with the job so Resume (CLI, History or window) keeps the same policy unless overridden. */
	UPROPERTY()
	bool bHasSavedOptions = false;

	UPROPERTY()
	FString LocalChanges;

	UPROPERTY()
	FString Portability;

	UPROPERTY()
	int32 PathLengthBudget = 0;

	UPROPERTY()
	bool bStrictPathLength = false;

	UPROPERTY()
	bool bCheckWriteAccess = false;

	UPROPERTY()
	FString SourceControl;

	UPROPERTY()
	int32 MinimumFreeSpaceGB = -1;

	UPROPERTY()
	bool bVerifyActorIdentity = false;
};

/** One package found under the source path before the move. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverPackage
{
	GENERATED_BODY()

	/** Package name at the source path. */
	UPROPERTY()
	FString PackageName;

	/** Class of the package's main asset, or "Unknown" when the asset registry had no entry. */
	UPROPERTY()
	FString ClassName;

	UPROPERTY()
	bool bIsMap = false;

	UPROPERTY()
	bool bIsVfx = false;

	/** Lower resaves first (user-defined structs and enums before the assets that use them). */
	UPROPERTY()
	int32 Priority = 1;
};

USTRUCT()
struct ASSETMOVER_API FAssetMoverInventory
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<FAssetMoverPackage> Packages;

	UPROPERTY()
	int32 ContentFiles = 0;

	UPROPERTY()
	int64 ContentBytes = 0;

	UPROPERTY()
	int32 ExternalActorFiles = 0;

	UPROPERTY()
	int32 ExternalObjectFiles = 0;

	UPROPERTY()
	int64 ExternalBytes = 0;
};

USTRUCT()
struct ASSETMOVER_API FAssetMoverStage
{
	GENERATED_BODY()

	UPROPERTY()
	FString Name;

	/** pending, running, done, skipped or failed. */
	UPROPERTY()
	FString Status;

	UPROPERTY()
	FString Detail;

	UPROPERTY()
	FString FinishedUtc;

	/** When this stage last began running. Unlike UpdatedUtc on the report it is not refreshed by later saves. Empty in older reports. */
	UPROPERTY()
	FString StartedUtc;
};

USTRUCT()
struct ASSETMOVER_API FAssetMoverMapResult
{
	GENERATED_BODY()

	/** Package name at the destination. */
	UPROPERTY()
	FString PackageName;

	UPROPERTY()
	int32 ExitCode = 0;

	/** The resave reported errors, so the map and its actor and object files were put back as they were just before it. */
	UPROPERTY()
	bool bRestored = false;

	UPROPERTY()
	FString LogPath;
};

/** One actor as a read-only worker saw it in a World Partition map. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverActorIdentity
{
	GENERATED_BODY()

	UPROPERTY()
	FString Guid;

	UPROPERTY()
	FString ActorPackage;

	UPROPERTY()
	FString Label;

	UPROPERTY()
	FString ClassName;

	/** The asset registry lists the actor file, so the map can find it. */
	UPROPERTY()
	bool bVisible = true;

	/** The actor loaded when asked for. */
	UPROPERTY()
	bool bLoadable = true;
};

/** Every actor of one map, before the move (read at the source) or after it (read at the destination). */
USTRUCT()
struct ASSETMOVER_API FAssetMoverMapActorInventory
{
	GENERATED_BODY()

	UPROPERTY()
	FString MapPackage;

	/** The map is a World Partition map, so actor identity is tracked. */
	UPROPERTY()
	bool bApplicable = false;

	/** The inventory covers every actor. False when the map or an actor could not be read. */
	UPROPERTY()
	bool bComplete = false;

	UPROPERTY()
	TArray<FAssetMoverActorIdentity> Actors;

	UPROPERTY()
	TArray<FString> Notes;
};

/** One package handled by a worker process. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverWorkerItem
{
	GENERATED_BODY()

	UPROPERTY()
	FString PackageName;

	/** saved, loaded, skipped_errors, load_failed or save_failed. */
	UPROPERTY()
	FString Result;

	UPROPERTY()
	TArray<FString> Messages;

	/** Set by the read-only "actors" worker: the map's actors as it found them. Empty for every other mode. */
	UPROPERTY()
	FAssetMoverMapActorInventory ActorInventory;
};

USTRUCT()
struct ASSETMOVER_API FAssetMoverWorkerReport
{
	GENERATED_BODY()

	/** resave or verify. */
	UPROPERTY()
	FString Mode;

	UPROPERTY()
	TArray<FAssetMoverWorkerItem> Items;

	UPROPERTY()
	int32 Succeeded = 0;

	UPROPERTY()
	int32 Problems = 0;
};

USTRUCT()
struct ASSETMOVER_API FAssetMoverPreview
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<FString> Added;

	UPROPERTY()
	TArray<FString> Retained;

	UPROPERTY()
	TArray<FString> Removed;

	UPROPERTY()
	TArray<FString> MissingDependencies;

	UPROPERTY()
	TArray<FString> OutsideReferencers;

	/**
	 * Local modification check of the destination against the baseline recorded by the last move: "none", "changes", or
	 * "unknown" (no baseline, or one that no longer fits this destination). Empty when the check did not run.
	 */
	UPROPERTY()
	FString LocalChangesState;

	/** Why the state is what it is, for example which job recorded the baseline. */
	UPROPERTY()
	FString LocalChangesNote;

	UPROPERTY()
	TArray<FString> LocallyModified;

	UPROPERTY()
	TArray<FString> LocallyAdded;

	UPROPERTY()
	TArray<FString> LocallyDeleted;

	/** True when the deep replacement comparison ran (-DeepCompare). The lists below are empty otherwise. */
	UPROPERTY()
	bool bDeepCompare = false;

	/** Exported objects of retained packages that the incoming package no longer has. */
	UPROPERTY()
	TArray<FString> RemovedObjects;

	/** Removed objects with one same-class newcomer in the same package, which looks like a rename. Nothing is redirected for them. */
	UPROPERTY()
	TArray<FString> RenamedObjects;

	/** Top-level assets whose class differs between the existing and the incoming package. */
	UPROPERTY()
	TArray<FString> ChangedClasses;

	/** Removed, renamed or reclassed objects that project packages still reference. */
	UPROPERTY()
	TArray<FString> MissingReferencedObjects;

	/** Project packages that import an affected object, as "package -> object". */
	UPROPERTY()
	TArray<FString> ProjectImporters;

	/** Retained packages, or referencers, that could not be read, so the comparison is incomplete for them. */
	UPROPERTY()
	TArray<FString> UnreadablePackages;
};

/** What one worker process is doing, for the progress window and anything watching progress.json. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverWorkerDiagnostics
{
	GENERATED_BODY()

	/** The worker's label, for example resave-assets or verify-map-Castle. */
	UPROPERTY()
	FString Worker;

	UPROPERTY()
	int64 ProcessId = 0;

	UPROPERTY()
	double ElapsedSeconds = 0.0;

	/** Seconds since the worker's package progress file last grew (since it started, before the first package). */
	UPROPERTY()
	double SecondsSincePackageProgress = 0.0;

	/** Seconds since the worker's log file last grew. */
	UPROPERTY()
	double SecondsSinceLogGrowth = 0.0;

	/** package_progress (recent package progress), log_only (only the log is growing), or idle (neither). */
	UPROPERTY()
	FString Activity;

	/** The limits the wait loop applies. Shown for information; the diagnostics never change them. */
	UPROPERTY()
	double IdleLimitSeconds = 0.0;

	UPROPERTY()
	double LogOnlyLimitSeconds = 0.0;

	UPROPERTY()
	FString LogPath;
};

/**
 * Live progress of a running job, rewritten about twice a second to Saved/AssetMover/Jobs/<JobId>/progress.json.
 * For anything watching a run from outside, such as an agent; the progress window reads the same values in process.
 */
USTRUCT()
struct ASSETMOVER_API FAssetMoverProgress
{
	GENERATED_BODY()

	UPROPERTY()
	FString JobId;

	/** move or restore. */
	UPROPERTY()
	FString Operation;

	/** Internal stage name, for example ResaveAssets. */
	UPROPERTY()
	FString Stage;

	/** The stage's name for people, for example "Resave assets". */
	UPROPERTY()
	FString StageLabel;

	/** 1-based position of the stage, and how many stages this run has. */
	UPROPERTY()
	int32 StageIndex = 0;

	UPROPERTY()
	int32 StageCount = 0;

	/** Items finished in the current step and how many there are (0 when unknown). */
	UPROPERTY()
	int32 Done = 0;

	UPROPERTY()
	int32 Total = 0;

	/** What is being worked on, for example a package name. */
	UPROPERTY()
	FString Current;

	/** One line for people, for example "Resaving assets: 213 of 442". */
	UPROPERTY()
	FString Message;

	/** 0 to 1 across the whole run. */
	UPROPERTY()
	float Overall = 0.f;

	/** running until the run ends, then the report's status. */
	UPROPERTY()
	FString Status;

	UPROPERTY()
	int64 ProcessId = 0;

	UPROPERTY()
	FString UpdatedUtc;

	/** One entry per running worker process (several during parallel map verification). Empty when no worker is running; absent in older files. */
	UPROPERTY()
	TArray<FAssetMoverWorkerDiagnostics> Workers;
};

/** One directory copied into a job's backup, with its verified file count and total bytes. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverBackupRoot
{
	GENERATED_BODY()

	UPROPERTY()
	FString Subdir;

	UPROPERTY()
	int32 Files = 0;

	UPROPERTY()
	int64 Bytes = 0;
};

/** One file recorded in a job's backup-manifest.json for exact rollback integrity verification. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverBackupFile
{
	GENERATED_BODY()

	/** Path relative to BackupDir, using forward slashes. */
	UPROPERTY()
	FString RelativePath;

	UPROPERTY()
	int64 Size = 0;

	UPROPERTY()
	FString Hash;
};

/** Per-file backup integrity manifest written to JobDir/backup-manifest.json during Backup. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverBackupManifest
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<FAssetMoverBackupFile> Files;

	/**
	 * Optional. A destination baseline (Saved/AssetMover/Baselines) reuses this layout with Kind "destination-baseline", the job that
	 * recorded it and the canonical destination folder it describes. Empty in a backup manifest and in files from 0.1.0 and 0.2.0.
	 */
	UPROPERTY()
	FString Kind;

	UPROPERTY()
	FString JobId;

	UPROPERTY()
	FString Destination;

	UPROPERTY()
	FString CanonicalDestination;

	UPROPERTY()
	FString CapturedUtc;
};

/** One actor that did not load or save, with enough detail to retry just that actor. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverActorFailure
{
	GENERATED_BODY()

	/** Package name of the destination map that owns the actor file. */
	UPROPERTY()
	FString OwningMap;

	/** Package name of the actor file. Empty when the failure covers every actor file of the map. */
	UPROPERTY()
	FString ActorPackage;

	/** map_load_failed, load_failed, skipped_errors, save_failed, crashed, invalid_path or other. */
	UPROPERTY()
	FString Category;

	/** The package the actor needed and could not find, when the loader said so. */
	UPROPERTY()
	FString Dependency;

	UPROPERTY()
	FString Detail;
};

/** The actor files a retry was asked to redo, written to the job folder before the retry runs. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverActorRetrySelection
{
	GENERATED_BODY()

	UPROPERTY()
	FString MapPackage;

	UPROPERTY()
	TArray<FString> ActorPackages;

	UPROPERTY()
	FString CreatedUtc;
};

/** The outcome of comparing one map's actors before and after the move. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverActorIdentityResult
{
	GENERATED_BODY()

	UPROPERTY()
	FString MapPackage;

	UPROPERTY()
	int32 ActorsBefore = 0;

	UPROPERTY()
	int32 ActorsAfter = 0;

	/** False when the source inventory could not be completed; the comparison is then partial and says so. */
	UPROPERTY()
	bool bBaselineComplete = false;

	UPROPERTY()
	TArray<FString> MissingGuids;

	UPROPERTY()
	TArray<FString> UnexpectedGuids;

	UPROPERTY()
	TArray<FString> DuplicateGuids;

	UPROPERTY()
	TArray<FString> NewlyInvisible;

	UPROPERTY()
	TArray<FString> NewlyUnloadable;

	UPROPERTY()
	FString Note;
};

/** One volume's forecast of the most disk space a job needs at once. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverSpaceForecast
{
	GENERATED_BODY()

	/** A folder on the volume, for people. */
	UPROPERTY()
	FString Path;

	/** The most extra space in use at one moment, above what is used before the job starts. */
	UPROPERTY()
	int64 PeakBytes = 0;

	/** The margin the settings ask to leave free. */
	UPROPERTY()
	int64 ReserveBytes = 0;

	/** -1 when the free space could not be read. */
	UPROPERTY()
	int64 FreeBytes = -1;

	/** The step at which the peak happens. */
	UPROPERTY()
	FString PeakPhase;

	/** False when PeakBytes plus ReserveBytes is more than FreeBytes. Unknown free space counts as sufficient and says so in Note. */
	UPROPERTY()
	bool bSufficient = true;

	UPROPERTY()
	FString Note;
};

/** What preflight found about who can write the files a job will change. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverWriteAccessSummary
{
	GENERATED_BODY()

	UPROPERTY()
	bool bChecked = false;

	/** off, check or require. */
	UPROPERTY()
	FString SourceControl;

	/** The provider's name, or "none" / "unavailable". */
	UPROPERTY()
	FString Provider;

	UPROPERTY()
	int32 Writable = 0;

	UPROPERTY()
	TArray<FString> ReadOnly;

	UPROPERTY()
	TArray<FString> LockedElsewhere;

	UPROPERTY()
	TArray<FString> Unknown;

	UPROPERTY()
	TArray<FString> Notes;
};

/** Run state and result. Rewritten after every stage, so a crashed run can resume. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverReport
{
	GENERATED_BODY()

	UPROPERTY()
	FAssetMoverJob Job;

	/**
	 * running, succeeded, succeeded_with_warnings, failed, blocked, stopped (by the person watching; resumable), dry_run,
	 * or rolled_back (after -Rollback; a rollback that fails leaves failed with a failed Rollback stage).
	 */
	UPROPERTY()
	FString Status;

	UPROPERTY()
	TArray<FAssetMoverStage> Stages;

	UPROPERTY()
	TArray<FString> Errors;

	UPROPERTY()
	TArray<FString> Warnings;

	/** Canonical path of the project that ran this job, so backups from a copied project are not deleted by mistake. */
	UPROPERTY()
	FString ProjectFile;

	UPROPERTY()
	FString BackupDir;

	/**
	 * Where Job.Source and Job.Destination were on disk (canonical) when the job last ran. Rollback ordering compares through these
	 * when a mount and its plugin are gone (a removed plugin whose Content linked into another mount). Empty in older reports.
	 */
	/**
	 * Why a rollback run without a progress window (a command-line rollback) was refused before it changed anything. The report is
	 * saved back as the move's own, so the editor shows this once when it next opens and then clears it.
	 */
	UPROPERTY()
	FString UnshownRollbackRefusal;

	/**
	 * True when a Backup stage run by a version that wrote no backup owner marker (v0.1.0) started and did not finish. Its folder,
	 * in this project's own backup directory, is then claimed as this job's instead of being refused; cleared once claimed.
	 */
	UPROPERTY()
	bool bLegacyBackupInterrupted = false;

	/**
	 * True when this job's Move stage was first run by a version that writes move-started.txt before it moves anything. Then a Move
	 * that failed or stopped without that marker moved nothing (MayHaveMoved).
	 */
	UPROPERTY()
	bool bTracksMoveStart = false;

	UPROPERTY()
	FString SourceDiskDir;

	UPROPERTY()
	FString DestinationDiskDir;

	/**
	 * The report's UpdatedUtc when this version first loaded it. For a stage without StartedUtc/FinishedUtc (a v0.1.0 report) it
	 * bounds when that stage last changed content; UpdatedUtc itself is refreshed by every later save, including a refused
	 * rollback, and would make the old job look newer. Set on the first resume of any report; only stages without times use it.
	 */
	UPROPERTY()
	FString LegacyUpdatedUtc;

	/** Set with LegacyUpdatedUtc when the report had no UpdatedUtc to keep: when the old report was last saved is unknown. */
	UPROPERTY()
	bool bLegacyUpdatedUnknown = false;

	/** Subdirectories under BackupDir created during Backup (for example Source, ExternalActors, Replaced/Content). */
	UPROPERTY()
	TArray<FString> BackedUpSubdirs;

	/** Verified file counts and sizes for each backed-up subdirectory, checked before rollback. */
	UPROPERTY()
	TArray<FAssetMoverBackupRoot> BackupRoots;

	UPROPERTY()
	bool bRedirectAdded = false;

	UPROPERTY()
	int32 PackagesResaved = 0;

	/** Packages left with their original bytes because their load logged errors. They still load through the redirect. */
	UPROPERTY()
	TArray<FString> PackagesNotResaved;

	/** Actor files saved again so the map path inside them matches their new folder. */
	UPROPERTY()
	int32 ActorFilesRehomed = 0;

	/**
	 * Actor files that could not be saved at their new folder. The asset registry ignores an actor file whose recorded
	 * map path does not match its folder, so these actors do not appear in their map until fixed by hand.
	 */
	UPROPERTY()
	TArray<FString> ActorFilesNotRehomed;

	/** Packages a saving worker process crashed on. A resumed run leaves them out; they keep their original bytes. */
	UPROPERTY()
	TArray<FString> CrashedPackages;

	/** Packages a verification worker process crashed on. Verification is incomplete for these packages. */
	UPROPERTY()
	TArray<FString> VerifyCrashedPackages;

	UPROPERTY()
	TArray<FAssetMoverMapResult> Maps;

	UPROPERTY()
	TArray<FString> RetryPackages;

	UPROPERTY()
	FAssetMoverPreview Preview;

	UPROPERTY()
	int32 VerifiedPackages = 0;

	UPROPERTY()
	TArray<FString> VerifyProblems;

	/** Files that still contain the old path as text (import source paths, struct defaults and similar). */
	UPROPERTY()
	int32 OldPathFiles = 0;

	UPROPERTY()
	TArray<FString> OldPathSamples;

	/**
	 * Actors that did not load or save while their map's actor files were updated, one record per actor file (or per map when
	 * the map itself did not load). Optional: reports from 0.1.0 and 0.2.0 have none and keep ActorFilesNotRehomed.
	 */
	UPROPERTY()
	TArray<FAssetMoverActorFailure> ActorFailures;

	/** Set while an actor retry is selected: the map and the actor files it redoes. Cleared when the retry finishes. */
	UPROPERTY()
	FString RetryActorMap;

	UPROPERTY()
	TArray<FString> RetryActorPackages;

	/** True when -VerifyActorIdentity was asked for on this job. */
	UPROPERTY()
	bool bActorIdentityRequested = false;

	UPROPERTY()
	TArray<FAssetMoverActorIdentityResult> ActorIdentityResults;

	/** Peak disk use per volume, as forecast by preflight. */
	UPROPERTY()
	TArray<FAssetMoverSpaceForecast> SpaceForecast;

	/** The write-access and source control check, when it ran. */
	UPROPERTY()
	FAssetMoverWriteAccessSummary WriteAccess;

	/** Which platforms' file naming rules were checked (native, win64, linux or both), and what they found. Empty in older reports. */
	UPROPERTY()
	FString PortabilityTarget;

	UPROPERTY()
	TArray<FString> PortabilityFindings;

	/**
	 * The destination baseline recorded when this job succeeded: how many files it covers. 0 when none was recorded. The baseline
	 * itself is in Saved/AssetMover/Baselines, and the one it replaced is kept in this job's folder until the job is rolled back.
	 */
	UPROPERTY()
	int32 BaselineFiles = 0;

	/** Shown to the user by the editor after the run. */
	UPROPERTY()
	bool bReported = false;

	UPROPERTY()
	FString StartedUtc;

	UPROPERTY()
	FString UpdatedUtc;
};

USTRUCT()
struct ASSETMOVER_API FAssetMoverBatch
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<FAssetMoverJob> Jobs;

	UPROPERTY()
	FString WarningPolicy = TEXT("stop");
};

USTRUCT()
struct ASSETMOVER_API FAssetMoverBatchItem
{
	GENERATED_BODY()

	UPROPERTY()
	FString JobId;

	UPROPERTY()
	FString Status = TEXT("pending");

	UPROPERTY()
	FString ReportPath;
};

USTRUCT()
struct ASSETMOVER_API FAssetMoverBatchProgress
{
	GENERATED_BODY()

	UPROPERTY()
	FString BatchId;

	UPROPERTY()
	FString Status = TEXT("pending");

	UPROPERTY()
	int32 NextJob = 0;

	UPROPERTY()
	TArray<FAssetMoverBatchItem> Items;
};


/** What a rollback would do, from -PreviewRollback. Written under Saved/AssetMover/RollbackPreviews, never to the job's own folder. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverRollbackFolder
{
	GENERATED_BODY()

	/** The live folder that is parked, then put back from the backup. */
	UPROPERTY()
	FString Live;

	UPROPERTY()
	int32 LiveFiles = 0;

	UPROPERTY()
	int64 LiveBytes = 0;

	/** The backup subfolder restored to Live, and what it holds. */
	UPROPERTY()
	FString BackupSubdir;

	UPROPERTY()
	int32 RestoreFiles = 0;

	UPROPERTY()
	int64 RestoreBytes = 0;
};

USTRUCT()
struct ASSETMOVER_API FAssetMoverRollbackPreview
{
	GENERATED_BODY()

	UPROPERTY()
	FString JobId;

	UPROPERTY()
	FString Source;

	UPROPERTY()
	FString Destination;

	UPROPERTY()
	FString GeneratedUtc;

	/** True when the rollback's own checks would pass if it ran now (except that a running editor is only noted). */
	UPROPERTY()
	bool bWouldProceed = false;

	/** The first check a rollback would refuse on. Empty when none. */
	UPROPERTY()
	FString Blocker;

	/** ok, or why the backup cannot be trusted. */
	UPROPERTY()
	FString BackupIntegrity;

	UPROPERTY()
	FString BackupOwnership;

	UPROPERTY()
	TArray<FString> NewerOverlappingJobs;

	UPROPERTY()
	TArray<FAssetMoverRollbackFolder> Folders;

	UPROPERTY()
	TArray<FString> RedirectsRemoved;

	UPROPERTY()
	TArray<FString> RedirectsRetained;

	/** Packages now at the destination that will not exist after the rollback (the pack, minus what a replaced backup brings back). */
	UPROPERTY()
	TArray<FString> PackagesDisappearing;

	/** Project assets outside the pack that reference a disappearing package, as "package -> disappearing package". */
	UPROPERTY()
	TArray<FString> ExternalReferencers;

	UPROPERTY()
	TArray<FAssetMoverSpaceForecast> SpaceForecast;

	UPROPERTY()
	TArray<FString> Notes;
};

/** One manifest job as the batch planner simulated it. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverPlanJob
{
	GENERATED_BODY()

	UPROPERTY()
	int32 Index = 0;

	UPROPERTY()
	FString Source;

	UPROPERTY()
	FString Destination;

	UPROPERTY()
	bool bReplaceExisting = false;

	/** ok, warning or conflict. */
	UPROPERTY()
	FString Status = TEXT("ok");

	UPROPERTY()
	TArray<FString> Notes;

	UPROPERTY()
	int64 SourceBytes = 0;

	UPROPERTY()
	int64 ReplacedBytes = 0;
};

/** The outcome of -PlanBatch: written to Saved/AssetMover/Plans/<PlanId>/plan.json, separate from any batch run. */
USTRUCT()
struct ASSETMOVER_API FAssetMoverBatchPlan
{
	GENERATED_BODY()

	UPROPERTY()
	FString PlanId;

	UPROPERTY()
	FString ManifestPath;

	UPROPERTY()
	FString GeneratedUtc;

	UPROPERTY()
	TArray<FAssetMoverPlanJob> Jobs;

	UPROPERTY()
	TArray<FString> Conflicts;

	UPROPERTY()
	TArray<FString> Warnings;

	UPROPERTY()
	TArray<FAssetMoverSpaceForecast> SpaceForecast;

	/** No conflicts. Warnings do not stop a batch. */
	UPROPERTY()
	bool bCanRun = true;
};
