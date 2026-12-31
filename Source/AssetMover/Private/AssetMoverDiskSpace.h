#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.h"

/**
 * Forecasts the most disk space a job needs at one moment on each volume it touches: the full backup, the copy a cross-volume move
 * stages, the snapshot of one package or map being resaved, and a rollback's parked and staged files, plus a reserve the settings
 * ask to leave free. Space a step frees or reuses (the old destination deleted after it is backed up, a same-volume rename) is
 * subtracted, not counted twice. Nothing here deletes anything to make room.
 */
namespace AssetMover::DiskSpace
{
	/** Space one step needs on one volume. */
	struct FDemand
	{
		/** A folder on the volume, for messages and for reading its free space. */
		FString Path;
		/** From GetVolumeKey(Path). */
		FString Volume;
		/** Extra bytes in use while the step runs. */
		int64 PeakBytes = 0;
		/** Bytes still in use (or, negative, freed) once the step is over. */
		int64 NetBytes = 0;
		FString Reason;
	};

	/** The demands of the steps that run at the same time (one step). Phases run one after another. */
	struct FPhase
	{
		FString Name;
		TArray<FDemand> Demands;
	};

	/** Free bytes on the volume holding a folder, or -1 when unknown. */
	using FFreeSpaceFn = TFunctionRef<int64(const FString& Path)>;

	/** Peak per volume across Phases. Unknown free space counts as sufficient and the forecast says so. */
	TArray<FAssetMoverSpaceForecast> Forecast(const TArray<FPhase>& Phases, FFreeSpaceFn GetFree, int64 ReserveBytes);

	/** Forecast with the real free space of each volume. */
	TArray<FAssetMoverSpaceForecast> Forecast(const TArray<FPhase>& Phases, int64 ReserveBytes);

	/** A demand on the volume holding Path. */
	FDemand MakeDemand(const FString& Path, int64 PeakBytes, int64 NetBytes, const FString& Reason);

	/** An identifier for the volume holding Path (its nearest existing folder): equal for two folders on one volume. */
	FString GetVolumeKey(const FString& Path);
	/** Free bytes on the volume holding Path (nearest existing folder). False when unknown. */
	bool GetFreeBytes(const FString& Path, int64& OutFreeBytes);

	/** Sizes the forecast of a move depends on. */
	struct FMoveSizes
	{
		FString SourceDir;
		FString DestinationDir;
		FString BackupDir;
		FString JobDir;
		/** Content, actor and object bytes of the source, and of the destination being replaced. */
		int64 SourceBytes = 0;
		int64 ReplacedBytes = 0;
		/** The biggest package with its sidecar files, and the biggest map with its actor and object files. */
		int64 LargestPackageBytes = 0;
		int64 LargestMapBytes = 0;
		bool bBackup = true;
		bool bReplace = false;
		/** Steps already finished, whose space is already in use. */
		bool bBackupDone = false;
		bool bClearDone = false;
		bool bMoveDone = false;
		bool bResaveDone = false;
	};

	TArray<FPhase> BuildMovePhases(const FMoveSizes& Sizes);

	/** One live folder a rollback parks and the backup folder that is staged back to take its place. */
	struct FRollbackFolder
	{
		FString LiveDir;
		int64 LiveBytes = 0;
		FString BackupDir;
		int64 BackupBytes = 0;
	};

	/** Parks every live folder in JobDir/rollback, then stages each backup folder beside its live one. */
	TArray<FPhase> BuildRollbackPhases(const TArray<FRollbackFolder>& Folders, const FString& JobDir);

	struct FFileSize
	{
		FString RelativePath;
		int64 Size = 0;
	};

	/**
	 * The biggest package (a .uasset/.umap with its .uexp/.ubulk/.uptnl sidecars that share its name) and the biggest map (the
	 * map's package plus every actor and object file under that map's folder).
	 */
	void FindLargest(const TArray<FFileSize>& Content, const TArray<FFileSize>& Actors, const TArray<FFileSize>& Objects, int64& OutLargestPackage, int64& OutLargestMap);

	int64 ReserveBytesFromGigabytes(int32 Gigabytes);

	/** One line per volume for people: "/path: needs 12.3 GB at its peak (Backup), 40 GB free". */
	FString Describe(const FAssetMoverSpaceForecast& Forecast);
}
