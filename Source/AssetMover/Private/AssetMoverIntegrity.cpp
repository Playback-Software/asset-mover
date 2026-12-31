#include "AssetMoverIntegrity.h"

#include "AssetRegistry/PackageReader.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/PackageSegment.h"
#include "UObject/CoreRedirects.h"
#include "UObject/PackageFileSummary.h"
#include "UObject/UObjectGlobals.h"

namespace AssetMover
{
	namespace
	{
		FString NormalizeObjectPath(const FSoftObjectPath& Path, TConstArrayView<FRedirectPair> MoveRedirects)
		{
			const FString PackageName = Path.GetLongPackageName();
			const FString Target = ResolveDependency(PackageName, MoveRedirects);
			return Target + Path.ToString().Mid(PackageName.Len());
		}

		TArray<FString> FindPackageFiles(const FString& Directory, const FString& Filename)
		{
			// Recovery removes new sidecars and overwrites old ones. A matching stem alone would
			// also roll back or delete source art, notes and other files alongside the asset.
			const FString Base = FPaths::GetBaseFilename(Filename);
			const FString OptionalBase = Base + FPackagePath::GetOptionalSegmentExtensionModifier();
			const EPackageExtension Header = FPackagePath::ParseExtension(Filename);
			const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
			TArray<FString> Files;
			IFileManager::Get().FindFiles(Files, *(Directory / (Base + TEXT(".*"))), true, false);
			Files.RemoveAll([&](const FString& File)
			{
				int32 ExtensionStart = 0;
				const EPackageExtension Extension = FPackagePath::ParseExtension(File, &ExtensionStart);
				if (Extension != Header && ExtensionToSegment(Extension) == EPackageSegment::Header)
				{
					return true;
				}
				const FStringView Stem = FStringView(File).Left(ExtensionStart);
				return !Stem.Equals(Base, Case) && !Stem.Equals(OptionalBase, Case);
			});
			return Files;
		}
	}

	FString ResolveDependency(const FString& Name, TConstArrayView<FRedirectPair> MoveRedirects)
	{
		for (const FRedirectPair& Redirect : MoveRedirects)
		{
			FString Mapped = RemapPackageName(Name, Redirect.OldRoot, Redirect.NewRoot);
			if (!Mapped.IsEmpty())
			{
				return Mapped;
			}
		}
		const FCoreRedirectObjectName Redirected = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Package,
			FCoreRedirectObjectName(NAME_None, NAME_None, FName(*Name)));
		return Redirected.PackageName.IsNone() ? Name : Redirected.PackageName.ToString();
	}

	void FPackageReferences::RecordExport(const FSoftObjectPath& Path, const FSoftObjectPath& ClassPath, FName NormalizedPath)
	{
		static const FSoftObjectPath MetadataClass(TEXT("/Script/CoreUObject.MetaData"));
		Exports.Add(NormalizedPath);
		ExportClasses.Add(NormalizedPath, FName(*ClassPath.ToString()));
		const FName Name = Path.GetAssetFName();
		if (ClassPath == MetadataClass && Path.GetSubPathString().IsEmpty() && (Name == NAME_PackageMetaData || Name == NAME_MetaData))
		{
			LegacyMetadataExports.Add(NormalizedPath);
		}
	}

	bool ReadPackageReferences(const FString& Filename, const FString& PackageName, TConstArrayView<FRedirectPair> MoveRedirects,
		FPackageReferences& Out, FString& OutError)
	{
		FPackageReader Reader;
		TMap<FSoftObjectPath, FPackageReader::FObjectData> Exports;
		TMap<FSoftObjectPath, FPackageReader::FObjectData> Imports;
		TMap<FName, bool> SoftPackages;
		if (!Reader.OpenPackageFile(PackageName, Filename) || !Reader.ReadLinkerObjects(Exports, Imports, SoftPackages))
		{
			OutError = FString::Printf(TEXT("Could not read the serialized references in %s."), *Filename);
			return false;
		}
		const FPackageFileSummary& Summary = Reader.GetPackageFileSummary();
		Out.bHasInlineMetadata = Summary.MetaDataOffset > 0 && Summary.MetaDataOffset < Summary.TotalHeaderSize;
		for (const auto& Import : Imports)
		{
			const FString Name = Import.Key.GetLongPackageName();
			if (Name.StartsWith(TEXT("/")) && FPackageName::IsValidTextForLongPackageName(Name) && !Name.StartsWith(TEXT("/Script/")))
			{
				Out.Imports.Add(FName(*NormalizeObjectPath(Import.Key, MoveRedirects)));
			}
		}
		const FString LevelPrefix = TEXT("PersistentLevel.");
		for (const auto& Export : Exports)
		{
			// Top-level assets and direct level actors have stable identities. Engine-generated subobjects
			// can be removed or renumbered during a normal save, particularly under World Partition.
			const FString& SubPath = Export.Key.GetSubPathString();
			const bool bLevelActor = SubPath.StartsWith(LevelPrefix) && SubPath.Find(TEXT("."), ESearchCase::CaseSensitive,
				ESearchDir::FromStart, LevelPrefix.Len()) == INDEX_NONE;
			if (Export.Key.IsValid() && (SubPath.IsEmpty() || bLevelActor))
			{
				Out.RecordExport(Export.Key, Export.Value.ClassPath, FName(*NormalizeObjectPath(Export.Key, MoveRedirects)));
			}
		}
		for (const auto& SoftPackage : SoftPackages)
		{
			Out.SoftPackages.Add(FName(*ResolveDependency(SoftPackage.Key.ToString(), MoveRedirects)));
		}
		return true;
	}

	bool CheckPackageImports(const FPackageReferences& References, const FString& PackageName, FString& OutError)
	{
		TSet<FName> Checked;
		for (const FName Import : References.Imports)
		{
			const FString Target = FPackageName::ObjectPathToPackageName(Import.ToString());
			const FName TargetName(*Target);
			if (!Checked.Contains(TargetName) && TargetName != FName(*PackageName))
			{
				Checked.Add(TargetName);
				if (!FPackageName::DoesPackageExist(Target))
				{
					OutError = FString::Printf(TEXT("%s needs missing package %s (import %s)."), *PackageName, *Target, *Import.ToString());
					return false;
				}
			}
		}
		return true;
	}

	bool CheckPreservedReferences(const FPackageReferences& Before, const FPackageReferences& After, FString& OutError)
	{
		for (const auto& Pair : { TPair<const TSet<FName>*, const TSet<FName>*>(&Before.Imports, &After.Imports),
			{ &Before.Exports, &After.Exports }, { &Before.SoftPackages, &After.SoftPackages } })
		{
			for (const FName Name : *Pair.Key)
			{
				// Unreal migrates the deprecated metadata object into the package header on save.
				if (!Pair.Value->Contains(Name) && !(Pair.Key == &Before.Exports && After.bHasInlineMetadata
					&& Before.LegacyMetadataExports.Contains(Name)))
				{
					OutError = FString::Printf(TEXT("The resave removed the serialized object or reference %s."), *Name.ToString());
					return false;
				}
			}
		}
		return true;
	}

	bool SnapshotPackage(const FString& Filename, const FString& Snapshot, FString& OutError)
	{
		const FString LiveDir = FPaths::GetPath(Filename);
		const TArray<FString> Files = FindPackageFiles(LiveDir, Filename);
		if (!Files.Contains(FPaths::GetCleanFilename(Filename)))
		{
			OutError = FString::Printf(TEXT("Could not find %s for its snapshot."), *Filename);
			return false;
		}
		if (!DeleteDirectory(Snapshot, OutError))
		{
			return false;
		}
		const FString SnapshotFiles = Snapshot / TEXT("Files");
		IFileManager::Get().MakeDirectory(*SnapshotFiles, true);
		for (const FString& File : Files)
		{
			if (IFileManager::Get().Copy(*(SnapshotFiles / File), *(LiveDir / File)) != COPY_OK)
			{
				OutError = FString::Printf(TEXT("Could not snapshot %s."), *(LiveDir / File));
				return false;
			}
		}
		if (!WriteTextAtomically(Snapshot / TEXT("filename.txt"), Filename))
		{
			OutError = FString::Printf(TEXT("Could not commit the package snapshot for %s."), *Filename);
			return false;
		}
		return true;
	}

	bool RecoverPackageSnapshot(const FString& Snapshot, const TArray<FString>& AllowedRoots, FString& OutError)
	{
		const FString Marker = Snapshot / TEXT("filename.txt");
		if (!FPaths::FileExists(Marker))
		{
			return true;
		}
		FString Filename;
		if (!FFileHelper::LoadFileToString(Filename, *Marker) || !FPackageName::IsPackageFilename(Filename)
			|| !AllowedRoots.ContainsByPredicate([&Filename](const FString& Root) { return FPaths::IsUnderDirectory(Filename, Root); }))
		{
			OutError = FString::Printf(TEXT("Invalid package snapshot at %s."), *Snapshot);
			return false;
		}
		const FString SnapshotFiles = Snapshot / TEXT("Files");
		const FString LiveDir = FPaths::GetPath(Filename);
		const TArray<FString> Files = FindPackageFiles(SnapshotFiles, Filename);
		if (!Files.Contains(FPaths::GetCleanFilename(Filename)))
		{
			OutError = FString::Printf(TEXT("The completed snapshot lacks %s."), *Filename);
			return false;
		}
		for (const FString& File : FindPackageFiles(LiveDir, Filename))
		{
			if (!Files.Contains(File) && !IFileManager::Get().Delete(*(LiveDir / File), false, true))
			{
				OutError = FString::Printf(TEXT("Could not remove %s during recovery."), *(LiveDir / File));
				return false;
			}
		}
		for (const FString& File : Files)
		{
			if (IFileManager::Get().Copy(*(LiveDir / File), *(SnapshotFiles / File), true, true) != COPY_OK)
			{
				OutError = FString::Printf(TEXT("Could not recover %s."), *(LiveDir / File));
				return false;
			}
		}
		// Commit the restore before deleting the copied files. A crash before that point leaves the whole snapshot.
		return IFileManager::Get().Delete(*Marker, true) && DeleteDirectory(Snapshot, OutError);
	}
}
