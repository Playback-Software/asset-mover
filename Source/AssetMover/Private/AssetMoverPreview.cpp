#include "AssetMoverPipeline.h"

#include "AssetMoverIntegrity.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Misc/PackageName.h"

using namespace AssetMover;

bool FAssetMoverPipeline::BuildPreview(FString& OutError)
{
	const TArray<FRedirectPair> Redirects = GetRedirectsForMove(Job.Source, Job.Destination);
	const TArray<FString> IncomingRoots = { SourceDir, SourceActorsDir, SourceObjectsDir };
	const TArray<FString> ExistingRoots = { DestinationDir, DestinationActorsDir, DestinationObjectsDir };
	TMap<FName, FString> Incoming;
	TSet<FName> Existing;
	for (int32 Index = 0; Index < Redirects.Num(); ++Index)
	{
		for (const bool bIncoming : { true, false })
		{
			TArray<FString> Files;
			IFileManager::Get().FindFilesRecursive(Files, *(bIncoming ? IncomingRoots[Index] : ExistingRoots[Index]), TEXT("*"), true, false);
			for (const FString& File : Files)
			{
				FString PackageName;
				if (!FPackageName::IsPackageFilename(File) || !FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
				{
					continue;
				}
				if (bIncoming)
				{
					const FString Mapped = RemapPackageName(PackageName, Redirects[Index].OldRoot, Redirects[Index].NewRoot);
					if (Mapped.IsEmpty())
					{
						OutError = FString::Printf(TEXT("Could not map %s in the preview."), *PackageName);
						return false;
					}
					Incoming.Add(FName(*Mapped), File);
				}
				else
				{
					Existing.Add(FName(*PackageName));
				}
			}
		}
	}

	FAssetMoverPreview& Preview = Report.Preview;
	Preview = FAssetMoverPreview();
	TSet<FString> Missing;
	for (const auto& Pair : Incoming)
	{
		const FString PackageName = Pair.Key.ToString();
		(Existing.Contains(Pair.Key) ? Preview.Retained : Preview.Added).Add(PackageName);
		FPackageReferences References;
		FString Error;
		if (!ReadPackageReferences(Pair.Value, PackageName, Redirects, References, Error))
		{
			Missing.Add(MoveTemp(Error));
			continue;
		}
		auto Check = [&](const FString& Dependency, const TCHAR* Kind)
		{
			if (Incoming.Contains(FName(*Dependency)))
			{
				return;
			}
			const bool bInOldDestination = Redirects.ContainsByPredicate([&Dependency](const FRedirectPair& Redirect)
			{
				return IsUnderContentPath(Dependency, Redirect.NewRoot);
			});
			if (bInOldDestination || !FPackageName::DoesPackageExist(Dependency))
			{
				Missing.Add(FString::Printf(TEXT("%s -> %s (%s)"), *PackageName, *Dependency, Kind));
			}
		};
		for (const FName Import : References.Imports)
		{
			Check(FPackageName::ObjectPathToPackageName(Import.ToString()), TEXT("hard"));
		}
		for (const FName SoftPackage : References.SoftPackages)
		{
			const FString Name = SoftPackage.ToString();
			if (Name.StartsWith(TEXT("/")) && FPackageName::IsValidTextForLongPackageName(Name) && !Name.StartsWith(TEXT("/Script/")))
			{
				Check(Name, TEXT("soft"));
			}
		}
	}
	Preview.MissingDependencies = Missing.Array();
	for (const FName Package : Existing)
	{
		if (!Incoming.Contains(Package))
		{
			Preview.Removed.Add(Package.ToString());
		}
	}

	if (!Preview.Removed.IsEmpty())
	{
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		Registry.SearchAllAssets(true);
		TSet<FString> Outside;
		const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
		for (const FString& Removed : Preview.Removed)
		{
			TArray<FName> Referencers;
			Registry.GetReferencers(FName(*Removed), Referencers);
			for (const FRedirectPair& Redirect : Redirects)
			{
				const FString OldName = RemapPackageName(Removed, Redirect.NewRoot, Redirect.OldRoot);
				if (!OldName.IsEmpty())
				{
					TArray<FName> OldReferencers;
					Registry.GetReferencers(FName(*OldName), OldReferencers);
					Referencers.Append(OldReferencers);
				}
			}
			for (const FName Ref : Referencers)
			{
				const FString Name = Ref.ToString();
				FString Filename;
				if (Redirects.ContainsByPredicate([&Name](const FRedirectPair& Redirect)
					{ return IsUnderContentPath(Name, Redirect.OldRoot) || IsUnderContentPath(Name, Redirect.NewRoot); })
					|| !ContentPathToDirectory(Name, Filename) || !FPaths::IsUnderDirectory(Filename, ProjectDir))
				{
					continue;
				}
				Outside.Add(Name + TEXT(" -> ") + Removed);
			}
		}
		Preview.OutsideReferencers = Outside.Array();
	}
	Preview.Added.Sort();
	Preview.Retained.Sort();
	Preview.Removed.Sort();
	Preview.MissingDependencies.Sort();
	Preview.OutsideReferencers.Sort();
	return true;
}
