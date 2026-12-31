#pragma once

#include "CoreMinimal.h"
#include "AssetMoverTypes.h"

/**
 * The review of a Replace before it runs: how the incoming pack differs from the one it replaces beyond which packages come and go
 * (deep compare), and which files at the destination someone changed since the last move (local changes). Everything here only
 * reads. Nothing is redirected, merged or repaired for what it finds.
 */
namespace AssetMover::DeepCompare
{
	/** One package as the comparison sees it. */
	struct FPackageShape
	{
		bool bReadable = false;
		/** Exported object path (for example /Game/Pack/Rock.Rock) to its class path. Both sides use destination names. */
		TMap<FString, FString> Exports;
	};

	struct FOutcome
	{
		TArray<FString> Removed;
		TArray<FString> Renamed;
		TArray<FString> ChangedClasses;
		TArray<FString> Unreadable;
		/** Object paths (lower case) whose references from other packages would break: removed, renamed away, or reclassed. */
		TSet<FString> Affected;
	};

	/** "/Game/Pack/Rock.Rock" is top level; "/Game/Pack/Map.Map:PersistentLevel.Actor" is not. */
	bool IsTopLevelObject(const FString& ObjectPath);

	/** Compares one retained package. Accumulates into InOut. */
	void ClassifyPackage(const FString& PackageName, const FPackageShape& Existing, const FPackageShape& Incoming, FOutcome& InOut);

	/**
	 * Which packages import an affected object. ImportsByPackage maps a project package to the object paths it imports. Output lines
	 * are "package -> object", and OutObjects lists each affected object that is still imported, both sorted.
	 */
	void FindImporters(const FOutcome& Outcome, const TMap<FString, TArray<FString>>& ImportsByPackage, TArray<FString>& OutImporters, TArray<FString>& OutObjects);
}

namespace AssetMover
{
	/**
	 * Fills the deep-compare lists of Preview for the retained packages of Source replacing Destination, and sets bDeepCompare.
	 * Reads package headers only. Packages it cannot read are listed, not skipped silently.
	 */
	bool BuildDeepCompare(const FString& Source, const FString& Destination, FAssetMoverPreview& InOutPreview, FString& OutError);

	/** Fills the local-change lists of Preview from the destination's recorded baseline. Reads and hashes the destination's files. */
	bool BuildLocalChanges(const FString& Destination, FAssetMoverPreview& InOutPreview, FString& OutError);

	/** One paragraph per finding group, for people (the editor's Review update section and report.md). Empty when there is nothing to say. */
	TArray<FString> DescribeUpdateReview(const FAssetMoverPreview& Preview);
}
