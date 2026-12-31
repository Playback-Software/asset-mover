#include "AssetMoverUpdateReview.h"

#include "AssetMoverBaseline.h"
#include "AssetMoverCore.h"
#include "AssetMoverIntegrity.h"
#include "AssetMoverText.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"

namespace AssetMover::DeepCompare
{
	bool IsTopLevelObject(const FString& ObjectPath)
	{
		return !ObjectPath.Contains(TEXT(":"));
	}

	void ClassifyPackage(const FString& PackageName, const FPackageShape& Existing, const FPackageShape& Incoming, FOutcome& InOut)
	{
		if (!Existing.bReadable || !Incoming.bReadable)
		{
			InOut.Unreadable.Add(FString::Printf(TEXT("%s (%s could not be read)"), *PackageName,
				!Existing.bReadable && !Incoming.bReadable ? TEXT("neither package") : !Existing.bReadable ? TEXT("the existing package") : TEXT("the incoming package")));
			return;
		}

		// Object paths compare without regard to case, as names do, but are reported as the files spell them.
		TMap<FString, FString> IncomingByKey;
		for (const TPair<FString, FString>& Pair : Incoming.Exports)
		{
			IncomingByKey.Add(Pair.Key.ToLower(), Pair.Value);
		}
		TSet<FString> ExistingKeys;
		struct FNamed
		{
			FString Path;
			FString Class;
		};
		TArray<FNamed> Missing;
		for (const TPair<FString, FString>& Pair : Existing.Exports)
		{
			const FString Key = Pair.Key.ToLower();
			ExistingKeys.Add(Key);
			const FString* NewClass = IncomingByKey.Find(Key);
			if (!NewClass)
			{
				Missing.Add({ Pair.Key, Pair.Value });
			}
			else if (IsTopLevelObject(Pair.Key) && !NewClass->Equals(Pair.Value, ESearchCase::IgnoreCase))
			{
				InOut.ChangedClasses.Add(FString::Printf(TEXT("%s: %s -> %s"), *Pair.Key, *Pair.Value, **NewClass));
				InOut.Affected.Add(Key);
			}
		}
		TArray<FNamed> Added;
		for (const TPair<FString, FString>& Pair : Incoming.Exports)
		{
			if (!ExistingKeys.Contains(Pair.Key.ToLower()))
			{
				Added.Add({ Pair.Key, Pair.Value });
			}
		}

		// One object gone and one of the same class and kind new: probably a rename. Anything less clear is a removal.
		for (const FNamed& Gone : Missing)
		{
			const bool bTop = IsTopLevelObject(Gone.Path);
			const int32 SameKindGone = Missing.FilterByPredicate([&](const FNamed& Other) { return IsTopLevelObject(Other.Path) == bTop && Other.Class.Equals(Gone.Class, ESearchCase::IgnoreCase); }).Num();
			TArray<FNamed> Candidates = Added.FilterByPredicate([&](const FNamed& Other) { return IsTopLevelObject(Other.Path) == bTop && Other.Class.Equals(Gone.Class, ESearchCase::IgnoreCase); });
			InOut.Affected.Add(Gone.Path.ToLower());
			if (SameKindGone == 1 && Candidates.Num() == 1)
			{
				InOut.Renamed.Add(FString::Printf(TEXT("%s -> %s (%s)"), *Gone.Path, *Candidates[0].Path, *Gone.Class));
			}
			else
			{
				InOut.Removed.Add(FString::Printf(TEXT("%s (%s)"), *Gone.Path, *Gone.Class));
			}
		}
	}

	void FindImporters(const FOutcome& Outcome, const TMap<FString, TArray<FString>>& ImportsByPackage, TArray<FString>& OutImporters, TArray<FString>& OutObjects)
	{
		OutImporters.Reset();
		OutObjects.Reset();
		TSet<FString> StillImported;
		for (const TPair<FString, TArray<FString>>& Pair : ImportsByPackage)
		{
			for (const FString& Import : Pair.Value)
			{
				const FString Key = Import.ToLower();
				FString Matched;
				if (Outcome.Affected.Contains(Key))
				{
					Matched = Key;
				}
				else
				{
					// An import of a sub-object ("Foo.Foo:Component") also depends on its asset.
					int32 Colon = INDEX_NONE;
					if (Key.FindChar(TEXT(':'), Colon) && Outcome.Affected.Contains(Key.Left(Colon)))
					{
						Matched = Key.Left(Colon);
					}
				}
				if (!Matched.IsEmpty())
				{
					OutImporters.AddUnique(FString::Printf(TEXT("%s -> %s"), *Pair.Key, *Import));
					StillImported.Add(Matched);
				}
			}
		}
		OutObjects = StillImported.Array();
		OutObjects.Sort();
		OutImporters.Sort();
	}
}

namespace AssetMover
{
	namespace
	{
		constexpr int32 MaxReferencersRead = 2000;

		struct FPackageFile
		{
			FString PackageName;
			FString Filename;
		};

		bool CollectPackages(const FString& Directory, const FString& RootContentPath, TMap<FString, FString>& OutByRelativeName)
		{
			TArray<FString> Files;
			IFileManager::Get().FindFilesRecursive(Files, *Directory, TEXT("*"), true, false);
			for (const FString& File : Files)
			{
				FString PackageName;
				if (!FPackageName::IsPackageFilename(File) || !FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
				{
					continue;
				}
				if (!IsUnderContentPath(PackageName, RootContentPath))
				{
					return false;
				}
				OutByRelativeName.Add(PackageName.Mid(RootContentPath.Len()).ToLower(), File);
			}
			return true;
		}

		DeepCompare::FPackageShape MakeShape(const FString& Filename, const FString& PackageName, TConstArrayView<FRedirectPair> Redirects)
		{
			DeepCompare::FPackageShape Shape;
			FPackageReferences References;
			FString Error;
			if (!ReadPackageReferences(Filename, PackageName, Redirects, References, Error))
			{
				return Shape;
			}
			Shape.bReadable = true;
			for (const FName Export : References.Exports)
			{
				const FName* Class = References.ExportClasses.Find(Export);
				Shape.Exports.Add(Export.ToString(), Class ? Class->ToString() : FString());
			}
			return Shape;
		}
	}

	bool BuildDeepCompare(const FString& Source, const FString& Destination, FAssetMoverPreview& InOutPreview, FString& OutError)
	{
		InOutPreview.bDeepCompare = true;
		InOutPreview.RemovedObjects.Reset();
		InOutPreview.RenamedObjects.Reset();
		InOutPreview.ChangedClasses.Reset();
		InOutPreview.MissingReferencedObjects.Reset();
		InOutPreview.ProjectImporters.Reset();
		InOutPreview.UnreadablePackages.Reset();

		const TArray<FRedirectPair> Redirects = GetRedirectsForMove(Source, Destination);
		DeepCompare::FOutcome Outcome;
		TSet<FString> AffectedPackages;
		for (const FRedirectPair& Redirect : Redirects)
		{
			FString IncomingDir, ExistingDir;
			if (!ContentPathToDirectory(Redirect.OldRoot, IncomingDir) || !ContentPathToDirectory(Redirect.NewRoot, ExistingDir))
			{
				OutError = FString::Printf(TEXT("Could not map %s to a folder."), *Redirect.OldRoot);
				return false;
			}
			TMap<FString, FString> Incoming;
			TMap<FString, FString> Existing;
				if (!CollectPackages(IncomingDir, Redirect.OldRoot, Incoming) || !CollectPackages(ExistingDir, Redirect.NewRoot, Existing))
			{
				OutError = TEXT("A package file lies outside the folder it was found in.");
				return false;
			}
			TArray<FString> Keys;
			Incoming.GetKeys(Keys);
			Keys.Sort();
			for (const FString& Key : Keys)
			{
				const FString* ExistingFile = Existing.Find(Key);
				if (!ExistingFile)
				{
					continue;
				}
				// The same relative name, as on disk: the destination's own spelling for the existing package.
				FString ExistingName;
				FPackageName::TryConvertFilenameToLongPackageName(*ExistingFile, ExistingName);
				FString IncomingName;
				FPackageName::TryConvertFilenameToLongPackageName(Incoming[Key], IncomingName);
				const DeepCompare::FPackageShape ExistingShape = MakeShape(*ExistingFile, ExistingName, {});
				const DeepCompare::FPackageShape IncomingShape = MakeShape(Incoming[Key], IncomingName, Redirects);
				const int32 Before = Outcome.Affected.Num();
				DeepCompare::ClassifyPackage(ExistingName, ExistingShape, IncomingShape, Outcome);
				if (Outcome.Affected.Num() != Before)
				{
					AffectedPackages.Add(ExistingName);
				}
			}
		}

		// Who in the project still points at something that changed? Their imports are read, never rewritten.
		TMap<FString, TArray<FString>> ImportsByPackage;
		if (!Outcome.Affected.IsEmpty())
		{
			IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
			if (IsRunningCommandlet())
			{
				Registry.SearchAllAssets(true);
			}
			const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			TSet<FName> Referencers;
			for (const FString& Package : AffectedPackages)
			{
				TArray<FName> Found;
				Registry.GetReferencers(FName(*Package), Found);
				for (const FRedirectPair& Redirect : Redirects)
				{
					const FString OldName = RemapPackageName(Package, Redirect.NewRoot, Redirect.OldRoot);
					if (!OldName.IsEmpty())
					{
						Registry.GetReferencers(FName(*OldName), Found);
					}
				}
				Referencers.Append(Found);
			}
			int32 Read = 0;
			for (const FName Referencer : Referencers)
			{
				const FString Name = Referencer.ToString();
				FString Filename;
				if (Redirects.ContainsByPredicate([&Name](const FRedirectPair& Redirect) { return IsUnderContentPath(Name, Redirect.OldRoot) || IsUnderContentPath(Name, Redirect.NewRoot); })
					|| !ContentPathToDirectory(Name, Filename) || !FPaths::IsUnderDirectory(Filename, ProjectDir))
				{
					continue;
				}
				FString PackageFile;
				if (!FPackageName::DoesPackageExist(Name, &PackageFile))
				{
					continue;
				}
				if (++Read > MaxReferencersRead)
				{
					Outcome.Unreadable.Add(FString::Printf(TEXT("%d more referencing packages were not read (limit %d); the importer list is incomplete."), Referencers.Num() - MaxReferencersRead, MaxReferencersRead));
					break;
				}
				FPackageReferences References;
				FString ReadError;
				if (!ReadPackageReferences(PackageFile, Name, Redirects, References, ReadError))
				{
					Outcome.Unreadable.Add(FString::Printf(TEXT("%s (a project package that references this pack could not be read)"), *Name));
					continue;
				}
				TArray<FString>& Imports = ImportsByPackage.FindOrAdd(Name);
				for (const FName Import : References.Imports)
				{
					Imports.Add(Import.ToString());
				}
			}
		}

		TArray<FString> Importers;
		TArray<FString> Referenced;
		DeepCompare::FindImporters(Outcome, ImportsByPackage, Importers, Referenced);
		InOutPreview.RemovedObjects = Outcome.Removed;
		InOutPreview.RenamedObjects = Outcome.Renamed;
		InOutPreview.ChangedClasses = Outcome.ChangedClasses;
		InOutPreview.MissingReferencedObjects = Referenced;
		InOutPreview.ProjectImporters = Importers;
		InOutPreview.UnreadablePackages = Outcome.Unreadable;
		InOutPreview.RemovedObjects.Sort();
		InOutPreview.RenamedObjects.Sort();
		InOutPreview.ChangedClasses.Sort();
		InOutPreview.UnreadablePackages.Sort();
		return true;
	}

	bool BuildLocalChanges(const FString& Destination, FAssetMoverPreview& InOutPreview, FString& OutError)
	{
		FString ContentDir, ActorsDir, ObjectsDir;
		if (!ContentPathToDirectory(Destination, ContentDir) || !ContentPathToDirectory(GetExternalActorsPath(Destination), ActorsDir)
			|| !ContentPathToDirectory(GetExternalObjectsPath(Destination), ObjectsDir))
		{
			OutError = FString::Printf(TEXT("Could not map %s to folders on disk."), *Destination);
			return false;
		}
		return Baseline::Compare(CanonicalProjectPath(ContentDir), Baseline::MakeFolders(ContentDir, ActorsDir, ObjectsDir), InOutPreview, OutError);
	}

	TArray<FString> DescribeUpdateReview(const FAssetMoverPreview& Preview)
	{
		TArray<FString> Lines;
		auto Add = [&Lines](const TCHAR* Title, const TArray<FString>& Items)
		{
			if (!Items.IsEmpty())
			{
				Lines.Add(FString::Printf(TEXT("%s (%d): %s%s"), Title, Items.Num(), *FString::Join(TArray<FString>(Items.GetData(), FMath::Min(Items.Num(), 3)), TEXT("; ")), Items.Num() > 3 ? TEXT("; ...") : TEXT("")));
			}
		};
		if (Preview.LocalChangesState == TEXT("unknown"))
		{
			Lines.Add(FString::Printf(TEXT("Local changes are unknown: %s"), *Preview.LocalChangesNote));
		}
		else if (Preview.LocalChangesState == TEXT("none"))
		{
			Lines.Add(TEXT("No local changes since the last move recorded this destination."));
		}
		Add(TEXT("Locally modified"), Preview.LocallyModified);
		Add(TEXT("Locally added"), Preview.LocallyAdded);
		Add(TEXT("Locally deleted"), Preview.LocallyDeleted);
		Add(TEXT("Removed objects"), Preview.RemovedObjects);
		Add(TEXT("Renamed objects"), Preview.RenamedObjects);
		Add(TEXT("Changed asset classes"), Preview.ChangedClasses);
		Add(TEXT("Referenced objects that will be missing"), Preview.MissingReferencedObjects);
		Add(TEXT("Project packages that import them"), Preview.ProjectImporters);
		Add(TEXT("Not readable"), Preview.UnreadablePackages);
		return Lines;
	}
}
