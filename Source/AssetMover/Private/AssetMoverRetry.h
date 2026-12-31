#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.h"

/** Choosing which failed actors to redo: parsing a selection, checking it belongs to the job and the map, and keeping the rest. */
namespace AssetMover::Retry
{
	/** One package name per line; blank lines and lines starting with # or // are ignored; names are trimmed and de-duplicated. */
	TArray<FString> ParseSelectionFile(const FString& Text);

	/** The package a loader message says is missing ("Needs /Game/X/Y, which is not in the project."), or empty. */
	FString ExtractDependency(const TArray<FString>& Messages);

	/** "map_load_failed" for the map's own load, otherwise the worker result ("load_failed", "skipped_errors", "save_failed"...) or "other". */
	FString CategoryForResult(const FString& Result, bool bMapItself);

	FAssetMoverActorFailure MakeFailure(const FString& OwningMap, const FString& ActorPackage, const FString& Result, const TArray<FString>& Messages, bool bMapItself);

	/**
	 * Checks a request to retry actors in one map against the job's report. Every actor package must lie in that map's external
	 * actor folder and be either a recorded failure of that map or an actor file that exists now (ActorFileExists). With no actors
	 * requested the selection is every recorded failure of the map, or the whole map when a failure covers all its actor files.
	 * DestinationMaps are the job's maps at the destination; MapRequested may name the map at the source or the destination.
	 */
	bool ValidateSelection(const FAssetMoverReport& Report, const FString& MapRequested, const TArray<FString>& RequestedActors,
		const TArray<FString>& DestinationMaps, TFunctionRef<bool(const FString& ActorPackage)> ActorFileExists,
		FAssetMoverActorRetrySelection& OutSelection, FString& OutError);

	/** True when an unmatched START package in a crashed worker should be added to CrashedPackages. A rehome map load crash must retry instead of skipping the map. */
	bool ShouldRecordCrash(const FString& Mode, const FString& CrashedPackage, const FString& FirstPackage);

	/**
	 * Keeps every finding the retry did not select: removes the failures of Map that were attempted (all of them when Attempted is
	 * empty, meaning the whole map) and adds the failures that remain after the retry.
	 */
	void MergeOutcome(TArray<FAssetMoverActorFailure>& InOutFailures, const FString& Map, const TArray<FString>& Attempted, const TArray<FAssetMoverActorFailure>& Remaining);
}

/** Comparing a map's actors before and after a move by GUID. */
namespace AssetMover::ActorIdentity
{
	/** <JobDir>/actor-identity/<phase>-<md5 of the map's package name>.json, where phase is "before" or "after". */
	FString GetInventoryPath(const FString& JobDir, const FString& MapPackage, const FString& Phase);

	/** Pure comparison. Source and destination package names differ, so only GUIDs are compared. */
	FAssetMoverActorIdentityResult Diff(const FAssetMoverMapActorInventory& Before, const FAssetMoverMapActorInventory& After, const FString& DestinationMap);

	/** True when the comparison found anything a person should look at, including an incomplete inventory. */
	bool HasProblems(const FAssetMoverActorIdentityResult& Result);

	/** One line per kind of finding, for the report's verification problems. */
	TArray<FString> Describe(const FAssetMoverActorIdentityResult& Result);
}

/** Live worker diagnostics for progress.json and the progress window. */
namespace AssetMover::Diagnostics
{
	/** How recent counts as "now" when naming a worker's activity. */
	constexpr double RecentSeconds = 30.0;

	/** package_progress when packages are advancing, log_only when only the log grows, otherwise idle. */
	FString ClassifyActivity(double SecondsSincePackageProgress, double SecondsSinceLogGrowth);

	FAssetMoverWorkerDiagnostics Make(const FString& Worker, int64 ProcessId, double ElapsedSeconds, double SecondsSincePackageProgress,
		double SecondsSinceLogGrowth, double IdleLimitSeconds, double LogOnlyLimitSeconds, const FString& InLogPath);

	/** "resave-assets: packages advancing (last 3 s ago), log 1 s ago". Observational text only. */
	FString Describe(const FAssetMoverWorkerDiagnostics& Worker);
}
