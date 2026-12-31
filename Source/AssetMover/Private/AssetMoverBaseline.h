#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.h"

/**
 * The record of what a pack's folders held when the last move or update into them finished, so a later Replace can tell which
 * files someone changed by hand in the meantime. The record is a manifest of sizes and MD5 hashes under
 * Saved/AssetMover/Baselines, one per canonical destination folder. A binary package is never merged: the comparison only
 * reports, and the mandatory backup stays the way back.
 */
namespace AssetMover::Baseline
{
	/** Files that differ between a baseline and the folders as they are now. */
	struct FChangeSet
	{
		TArray<FString> Modified;
		TArray<FString> Added;
		TArray<FString> Deleted;

		bool HasChanges() const { return !Modified.IsEmpty() || !Added.IsEmpty() || !Deleted.IsEmpty(); }
	};

	/** Pure comparison: Modified (size or hash differs), Added (only in Current), Deleted (only in Baseline), each sorted. */
	FChangeSet Diff(const FAssetMoverBackupManifest& Baseline, const FAssetMoverBackupManifest& Current);

	enum class EState : uint8
	{
		/** No baseline has been recorded for this destination. */
		Missing,
		/** A baseline exists but describes another folder, kind or an empty pack, so it cannot be trusted. */
		Stale,
		/** The baseline can be compared. */
		Valid,
		/** The file exists but cannot be read. */
		Unreadable,
	};

	/** Pure: whether Baseline can be compared with the destination folder CanonicalDestination. OutNote says why not. */
	EState Judge(const FAssetMoverBackupManifest& Baseline, const FString& CanonicalDestination, FString& OutNote);

	enum class EVerdict : uint8
	{
		Clear,
		Warn,
		Block,
	};

	/**
	 * What a comparison means under Policy. Changes warn under Warn and block under Block; an unknown state (no baseline, or one that
	 * no longer fits) only ever warns, because nothing proves a file was changed; Allow clears everything. OutMessage explains.
	 */
	EVerdict Decide(const FAssetMoverPreview& Preview, EAssetMoverLocalChangesPolicy Policy, FString& OutMessage);

	/** Saved/AssetMover/Baselines. */
	FString GetBaselinesDirectory();
	/** Folder name for one destination: the MD5 of its canonical path. */
	FString GetKey(const FString& CanonicalDestination);
	FString GetBaselinePath(const FString& CanonicalDestination);

	/** The folders a baseline covers, labelled Content, ExternalActors and ExternalObjects. */
	TArray<TPair<FString, FString>> MakeFolders(const FString& ContentDir, const FString& ActorsDir, const FString& ObjectsDir);

	/** Reads and judges the baseline of a destination. Only reads. */
	EState Load(const FString& CanonicalDestination, FAssetMoverBackupManifest& OutBaseline, FString& OutNote);

	/**
	 * Compares the destination's folders with its baseline. The Preview gets the state, the note and the three lists.
	 * Read-only. Returns false only when the folders could not be read; a missing or stale baseline is a state ("unknown"), not an error.
	 */
	bool Compare(const FString& CanonicalDestination, const TArray<TPair<FString, FString>>& Folders, FAssetMoverPreview& InOutPreview, FString& OutError);

	/**
	 * After a successful move: records the destination's folders as the new baseline for JobId. The baseline it replaces is kept in
	 * JobDir (baseline-previous.json, or baseline-previous-none.txt when there was none) so a rollback can put it back. Called again
	 * for the same job (a retry), it refreshes the baseline and keeps what was saved the first time. Returns the number of files.
	 */
	bool Capture(const FAssetMoverJob& Job, const FString& CanonicalDestination, const TArray<TPair<FString, FString>>& Folders, const FString& JobDir, int32& OutFiles, FString& OutError);

	/** True when Finish() should record a fresh destination baseline. Retries skip it so later hand edits are not recorded as the pack's own. */
	bool ShouldRecordOnFinish(bool bIsRetry, bool bIsRollback);

	/** After a rollback: when the current baseline is JobId's, puts back the one it replaced, or removes it when there was none. */
	bool RestoreAfterRollback(const FString& JobId, const FString& CanonicalDestination, const FString& JobDir, FString& OutError);
}
