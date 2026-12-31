#pragma once

#include "AssetMoverCore.h"

namespace AssetMover
{
	struct FPackageReferences
	{
		TSet<FName> Imports;
		TSet<FName> Exports;
		TSet<FName> SoftPackages;
		TSet<FName> LegacyMetadataExports;
		/** Class path of each recorded export (a name like /Script/Engine.StaticMesh), keyed like Exports. */
		TMap<FName, FName> ExportClasses;
		bool bHasInlineMetadata = false;

		void RecordExport(const FSoftObjectPath& Path, const FSoftObjectPath& ClassPath, FName NormalizedPath);
	};

	bool ReadPackageReferences(const FString& Filename, const FString& PackageName, TConstArrayView<FRedirectPair> MoveRedirects,
		FPackageReferences& Out, FString& OutError);
	bool CheckPackageImports(const FPackageReferences& References, const FString& PackageName, FString& OutError);
	bool CheckPreservedReferences(const FPackageReferences& Before, const FPackageReferences& After, FString& OutError);
	FString ResolveDependency(const FString& Name, TConstArrayView<FRedirectPair> MoveRedirects);

	/** One saving worker per job. A marker keeps its current package recoverable across interruptions. */
	bool SnapshotPackage(const FString& Filename, const FString& Snapshot, FString& OutError);
	bool RecoverPackageSnapshot(const FString& Snapshot, const TArray<FString>& AllowedRoots, FString& OutError);
}
