#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.h"

/**
 * Write-access preflight. Builds the set of files a move would change (moved, added, removed, resaved, configuration edits), reads
 * their state from the file system and, when asked, from the editor's source control provider, and groups what it finds. It only
 * reads: it never checks out, locks, unlocks, reverts or submits, and a dry run makes no write probes.
 */
namespace AssetMover::WriteAccess
{
	enum class EChange : uint8
	{
		/** An existing file leaves its folder. */
		Move,
		/** A new file appears at the destination. */
		Add,
		/** An existing destination file is deleted (Replace). */
		Remove,
		/** A package is loaded and saved again after the move. */
		Resave,
		/** A configuration file is edited. */
		ConfigEdit,
	};

	enum class EState : uint8
	{
		Writable,
		ReadOnly,
		LockedElsewhere,
		/** Source control is on but the provider could not say, or was not reachable. */
		Unknown,
	};

	struct FPlannedChange
	{
		FString Path;
		EChange Kind = EChange::Move;
	};

	/** What was found out about one file. Plain values, so the grouping can be tested without a file system or a provider. */
	struct FFileFacts
	{
		bool bExists = false;
		bool bReadOnlyOnDisk = false;
		/** The provider was asked about this file and answered. */
		bool bProviderAnswered = false;
		bool bCheckedOutByOther = false;
		/** The provider answered "unknown". */
		bool bProviderUnknown = false;
	};

	/** True when this kind of change fails or loses work on a read-only file. */
	bool NeedsWriteAccessToExistingFile(EChange Kind);

	/** The state of one file. bProviderRequired: source control is Check or Require, so a missing or unknown answer is Unknown. */
	EState Classify(const FFileFacts& Facts, bool bProviderRequired);

	struct FFinding
	{
		FString Path;
		EChange Kind = EChange::Move;
		EState State = EState::Writable;
		FString Detail;
	};

	struct FGroups
	{
		TArray<FFinding> ReadOnly;
		TArray<FFinding> LockedElsewhere;
		TArray<FFinding> Unknown;
		int32 Writable = 0;
	};

	FGroups Group(const TArray<FFinding>& Findings);

	struct FDecision
	{
		TArray<FString> Blockers;
		TArray<FString> Warnings;
	};

	/**
	 * What the groups mean for the run. Read-only files that would be removed, resaved or edited block when write access is checked
	 * or source control is required; locked and unknown files block under Require and warn under Check. A provider that is not
	 * available blocks under Require and warns under Check.
	 */
	FDecision Decide(const FGroups& Groups, EAssetMoverSourceControlMode Mode, bool bCheckWriteAccess, bool bProviderAvailable);

	/** The summary kept in the report, with each list cut to MaxListed entries. */
	FAssetMoverWriteAccessSummary Summarize(const FGroups& Groups, EAssetMoverSourceControlMode Mode, const FString& Provider, int32 MaxListed = 50);

	FString ToString(EAssetMoverSourceControlMode Mode);
	bool TryParseMode(const FString& Text, EAssetMoverSourceControlMode& OutMode);
	FString ToString(EChange Kind);

	/**
	 * The files a move changes, from the listings preflight already made: SourceFiles leave (and are resaved at the destination
	 * when they are packages), ReplacedFiles are deleted by Replace, and the destination receives an Add for each source file
	 * that does not replace one. Paths are absolute.
	 */
	TArray<FPlannedChange> BuildChangeSet(const TArray<TPair<FString, FString>>& SourceToDestination, const TArray<FString>& ReplacedFiles, const TArray<FString>& ConfigFiles);

	/**
	 * Reads the state of each planned change. With Mode other than Off it asks the source control provider (read only) in batches.
	 * OutProviderAvailable and OutProviderName describe what could be used. Never changes any file.
	 */
	void Inspect(const TArray<FPlannedChange>& Changes, EAssetMoverSourceControlMode Mode, TArray<FFinding>& OutFindings, bool& OutProviderAvailable, FString& OutProviderName);
}
