#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.generated.h"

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
