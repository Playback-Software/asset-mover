#include "AssetMoverWorker.h"

#include "AssetCompilingManager.h"
#include "AssetMoverCore.h"
#include "AssetMoverIntegrity.h"
#include "AssetMoverLog.h"
#include "AssetMoverTypes.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "EditorWorldUtils.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeLock.h"
#include "Misc/ScopeExit.h"
#include "PackageHelperFunctions.h"
#include "Serialization/DeferredMessageLog.h"
#include "UObject/CoreRedirects.h"
#include "UObject/LinkerLoad.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "WorldPartition/WorldPartition.h"
#include "WorldPartition/WorldPartitionActorDescInstance.h"
#include "WorldPartition/WorldPartitionHandle.h"
#include "WorldPartition/WorldPartitionHelpers.h"

namespace AssetMover
{
	namespace
	{
		/** Collects the log output that can mean lost data (see IsLoadProblem) while one package loads or saves. */
		class FLoadProblemCapture : public FOutputDevice
		{
		public:
			void Begin()
			{
				FScopeLock Lock(&CriticalSection);
				Messages.Reset();
				bActive = true;
			}

			TArray<FString> End()
			{
				FScopeLock Lock(&CriticalSection);
				bActive = false;
				return MoveTemp(Messages);
			}

			virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
			{
				if (!IsLoadProblem(Verbosity, Category) || Category == LogAssetMover.GetCategoryName())
				{
					return;
				}
				FScopeLock Lock(&CriticalSection);
				if (bActive && Messages.Num() < 20)
				{
					Messages.Add(FString::Printf(TEXT("%s: %s"), *Category.ToString(), Text));
				}
			}

			virtual bool CanBeUsedOnAnyThread() const override { return true; }
			virtual bool CanBeUsedOnMultipleThreads() const override { return true; }

		private:
			FCriticalSection CriticalSection;
			TArray<FString> Messages;
			bool bActive = false;
		};

		/** Packages this one imports that exist nowhere, even through redirects; explains a package that loads empty. */
		TArray<FString> DescribeMissingImports(const UPackage* Package)
		{
			TArray<FString> Missing;
			const FLinkerLoad* Linker = FLinkerLoad::FindExistingLinkerForPackage(Package);
			if (!Linker)
			{
				return Missing;
			}
			for (const FObjectImport& Import : Linker->ImportMap)
			{
				// Import entries the linker could not resolve can be left named None; FindPackage on None is fatal.
				if (!Import.OuterIndex.IsNull() || Import.ClassName != NAME_Package || Import.ObjectName.IsNone())
				{
					continue;
				}
				const FString Name = Import.ObjectName.ToString();
				if (Name.StartsWith(TEXT("/Script/")))
				{
					continue;
				}
				const FCoreRedirectObjectName Redirected = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Package,
					FCoreRedirectObjectName(NAME_None, NAME_None, Import.ObjectName));
				const FString Target = Redirected.PackageName.IsNone() ? Name : Redirected.PackageName.ToString();
				if (!FPackageName::IsValidLongPackageName(Target))
				{
					continue;
				}
				if (!FindPackage(nullptr, *Target) && !FPackageName::DoesPackageExist(Target))
				{
					Missing.AddUnique(FString::Printf(TEXT("Needs %s, which is not in the project."), *Name));
				}
			}
			return Missing;
		}

		/**
		 * Loads every World Partition actor of a map the way ResavePackages does, one at a time, and reports the ones that
		 * fail. Loading the map package alone loads none of them.
		 */
		bool LoadAllWorldPartitionActors(UPackage* MapPackage, FLoadProblemCapture& Capture, TArray<FString>& OutMessages)
		{
			UWorld* World = UWorld::FindWorldInPackage(MapPackage);
			if (!World || !World->GetWorldPartition())
			{
				return true;
			}

			UWorld::InitializationValues Values;
			Values.RequiresHitProxies(false);
			Values.ShouldSimulatePhysics(false);
			Values.EnableTraceCollision(false);
			Values.CreateNavigation(false);
			Values.CreateAISystem(false);
			Values.AllowAudioPlayback(false);
			Values.CreatePhysicsScene(true);
			FScopedEditorWorld EditorWorld(World, Values);

			UWorldPartition* WorldPartition = World->GetWorldPartition();
			int32 Actors = 0;
			int32 Failed = 0;
			Capture.Begin();
			FWorldPartitionHelpers::ForEachActorDescInstance(WorldPartition, [&](const FWorldPartitionActorDescInstance* ActorDescInstance)
			{
				++Actors;
				FWorldPartitionReference Reference(WorldPartition, ActorDescInstance->GetGuid());
				if (!Reference.GetActor() && ++Failed <= 5)
				{
					OutMessages.Add(FString::Printf(TEXT("Actor %s (%s) did not load."),
						*ActorDescInstance->GetActorLabelOrName().ToString(), *ActorDescInstance->GetActorPackage().ToString()));
				}
				if (FWorldPartitionHelpers::ShouldCollectGarbage())
				{
					FWorldPartitionHelpers::DoCollectGarbage();
				}
				return true;
			});
			FDeferredMessageLog::Flush();
			OutMessages.Append(Capture.End());
			UE_LOG(LogAssetMover, Display, TEXT("Loaded %d of %d World Partition actors of %s."), Actors - Failed, Actors, *MapPackage->GetName());
			if (Failed > 5)
			{
				OutMessages.Add(FString::Printf(TEXT("... %d actors did not load in all, of %d."), Failed, Actors));
			}
			return OutMessages.IsEmpty();
		}

		/**
		 * The asset registry ignores an actor file whose folder does not match the map path recorded inside it
		 * (FAssetRegistryImpl::ShouldSkipGatheredAsset), and World Partition finds actors only through the registry.
		 * Returns false, with a message, when some of a map's actor files are invisible to it.
		 */
		bool CheckMapActorsVisible(const FString& MapPackageName, FString& OutMessage)
		{
			const FString ActorsPath = ULevel::GetExternalActorsPath(MapPackageName);
			FString ActorsDir;
			if (!ContentPathToDirectory(ActorsPath, ActorsDir) || !IFileManager::Get().DirectoryExists(*ActorsDir))
			{
				return true;
			}

			TArray<FString> Files;
			IFileManager::Get().FindFilesRecursive(Files, *ActorsDir, *(TEXT("*") + FPackageName::GetAssetPackageExtension()), true, false);
			if (Files.IsEmpty())
			{
				return true;
			}

			IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
			AssetRegistry.ScanSynchronous({ ActorsPath }, TArray<FString>());
			FARFilter Filter;
			Filter.bRecursivePaths = true;
			Filter.bIncludeOnlyOnDiskAssets = true;
			Filter.PackagePaths.Add(FName(*ActorsPath));
			TArray<FAssetData> Assets;
			AssetRegistry.GetAssets(Filter, Assets);

			TSet<FName> VisiblePackages;
			for (const FAssetData& Asset : Assets)
			{
				VisiblePackages.Add(Asset.PackageName);
			}
			if (VisiblePackages.Num() >= Files.Num())
			{
				return true;
			}
			OutMessage = FString::Printf(TEXT("%d of %d actor files are not visible to the map, so those actors will not appear in it (the map path recorded inside them does not match their folder)."),
				Files.Num() - VisiblePackages.Num(), Files.Num());
			return false;
		}
	}

	namespace
	{
		/**
		 * Reads every actor of a World Partition map without changing anything: GUID, package, label, class, whether the actor loads, and
		 * which actor files on disk the asset registry cannot see. The registry-visible actors come from the map's descriptors.
		 */
		void CollectActorInventory(UPackage* MapPackage, const FString& MapName, FLoadProblemCapture& Capture, FAssetMoverMapActorInventory& Out)
		{
			Out = FAssetMoverMapActorInventory();
			Out.MapPackage = MapName;
			UWorld* World = UWorld::FindWorldInPackage(MapPackage);
			if (!World || !World->GetWorldPartition())
			{
				Out.bApplicable = false;
				Out.bComplete = true;
				Out.Notes.Add(TEXT("Not a World Partition map."));
				return;
			}
			Out.bApplicable = true;

			UWorld::InitializationValues Values;
			Values.RequiresHitProxies(false);
			Values.ShouldSimulatePhysics(false);
			Values.EnableTraceCollision(false);
			Values.CreateNavigation(false);
			Values.CreateAISystem(false);
			Values.AllowAudioPlayback(false);
			Values.CreatePhysicsScene(true);
			FScopedEditorWorld EditorWorld(World, Values);

			UWorldPartition* WorldPartition = World->GetWorldPartition();
			TSet<FName> DescriptorPackages;
			Capture.Begin();
			FWorldPartitionHelpers::ForEachActorDescInstance(WorldPartition, [&](const FWorldPartitionActorDescInstance* ActorDescInstance)
			{
				FAssetMoverActorIdentity& Actor = Out.Actors.AddDefaulted_GetRef();
				Actor.Guid = ActorDescInstance->GetGuid().ToString(EGuidFormats::Digits);
				Actor.ActorPackage = ActorDescInstance->GetActorPackage().ToString();
				Actor.Label = ActorDescInstance->GetActorLabelOrName().ToString();
				const UClass* NativeClass = ActorDescInstance->GetActorNativeClass();
				Actor.ClassName = NativeClass ? NativeClass->GetName() : ActorDescInstance->GetBaseClass().GetAssetName().ToString();
				Actor.bVisible = true;
				{
					FWorldPartitionReference Reference(WorldPartition, ActorDescInstance->GetGuid());
					Actor.bLoadable = Reference.GetActor() != nullptr;
				}
				DescriptorPackages.Add(ActorDescInstance->GetActorPackage());
				if (FWorldPartitionHelpers::ShouldCollectGarbage())
				{
					FWorldPartitionHelpers::DoCollectGarbage();
				}
				return true;
			});
			FDeferredMessageLog::Flush();
			const TArray<FString> Messages = Capture.End();
			for (int32 Index = 0; Index < Messages.Num() && Index < 5; ++Index)
			{
				Out.Notes.Add(Messages[Index]);
			}

			// Actor files the registry cannot see have no descriptor, so no GUID: they are recorded by package name, as not visible.
			FString ActorsDir;
			if (ContentPathToDirectory(ULevel::GetExternalActorsPath(MapName), ActorsDir) && IFileManager::Get().DirectoryExists(*ActorsDir))
			{
				TArray<FString> Files;
				IFileManager::Get().FindFilesRecursive(Files, *ActorsDir, *(TEXT("*") + FPackageName::GetAssetPackageExtension()), true, false);
				for (const FString& File : Files)
				{
					FString PackageName;
					if (FPackageName::TryConvertFilenameToLongPackageName(File, PackageName) && !DescriptorPackages.Contains(FName(*PackageName)))
					{
						FAssetMoverActorIdentity& Hidden = Out.Actors.AddDefaulted_GetRef();
						Hidden.ActorPackage = PackageName;
						Hidden.bVisible = false;
						Hidden.bLoadable = false;
					}
				}
			}
			Out.bComplete = true;
		}
	}

	namespace
	{
		/** Removes, in this process only, the package redirects that lead from a move's source to its destination. */
		bool SetAsideRedirects(const FString& From, const FString& To, const TArray<FString>& Packages)
		{
			for (const FRedirectPair& Pair : GetRedirectsForMove(From, To))
			{
				TArray<FString> Probes = Packages.FilterByPredicate([&Pair](const FString& Name) { return IsUnderContentPath(Name, Pair.OldRoot); });
				Probes.Add(Pair.OldRoot / TEXT("AssetMoverProbe"));
				for (const FString& Probe : Probes)
				{
					const FCoreRedirectObjectName ProbeName(NAME_None, NAME_None, FName(*Probe));
					TArray<const FCoreRedirect*> Found;
					FCoreRedirects::GetMatchingRedirects(ECoreRedirectFlags::Type_Package, ProbeName, Found);
					// Copies: removing a redirect invalidates the pointers.
					TArray<FCoreRedirect> Removals;
					for (const FCoreRedirect* Redirect : Found)
					{
						if (Redirect->NewName.PackageName.ToString().StartsWith(Pair.NewRoot + TEXT("/")))
						{
							Removals.Add(*Redirect);
						}
					}
					if (!Removals.IsEmpty())
					{
						FCoreRedirects::RemoveRedirectList(Removals, TEXT("AssetMover"));
					}
					const FCoreRedirectObjectName Still = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Package, ProbeName);
					if (IsUnderContentPath(Still.PackageName.ToString(), Pair.NewRoot))
					{
						UE_LOG(LogAssetMover, Error, TEXT("%s still redirects to %s, so the incoming package cannot be read."), *Probe, *Still.PackageName.ToString());
						return false;
					}
				}
			}
			return true;
		}
	}

	int32 RunWorker(const FString& ModeIn, const FString& ListPath, const FString& ReportPath, const FString& ProgressPath,
		const FString& ScanRoot, const FString& Snapshot, const FString& SetAsideFrom, const FString& SetAsideTo)
	{
		const FString Mode = ModeIn.ToLower();
		const bool bRehome = Mode == TEXT("rehome");
		const bool bSave = Mode == TEXT("resave") || bRehome;
		// "actors" is read only, like verify: it loads each map and reports its actors, and saves nothing.
		const bool bActors = Mode == TEXT("actors");
		if (!bSave && Mode != TEXT("verify") && !bActors)
		{
			UE_LOG(LogAssetMover, Error, TEXT("Unknown worker mode '%s'. Use resave, rehome, verify or actors."), *ModeIn);
			return 1;
		}

		TArray<FString> Packages;
		if (!FFileHelper::LoadFileToStringArray(Packages, *ListPath))
		{
			UE_LOG(LogAssetMover, Error, TEXT("Could not read the package list %s."), *ListPath);
			return 1;
		}

		// Only a reading worker may do this: a saving one must follow the project's redirects as the editor would.
		if (bActors && !SetAsideFrom.IsEmpty() && !SetAsideTo.IsEmpty() && !SetAsideRedirects(SetAsideFrom, SetAsideTo, Packages))
		{
			return 1;
		}

		TArray<FString> SaveRoots;
		if (bSave)
		{
			if (Snapshot.IsEmpty() || ScanRoot.IsEmpty())
			{
				UE_LOG(LogAssetMover, Error, TEXT("A saving worker requires a destination and snapshot directory."));
				return 1;
			}
			for (const FString& Root : { ScanRoot, GetExternalActorsPath(ScanRoot), GetExternalObjectsPath(ScanRoot) })
			{
				FString Directory;
				if (!ContentPathToDirectory(Root, Directory))
				{
					return 1;
				}
				SaveRoots.Add(MoveTemp(Directory));
			}
		}

		TUniquePtr<FArchive> Progress(ProgressPath.IsEmpty() ? nullptr : IFileManager::Get().CreateFileWriter(*ProgressPath, FILEWRITE_AllowRead));
		auto WriteProgress = [&Progress](const TCHAR* Event, const FString& PackageName)
		{
			if (Progress && !PackageName.IsEmpty())
			{
				FTCHARToUTF8 Utf8(*FString::Printf(TEXT("%s %s\n"), Event, *PackageName));
				Progress->Serialize(const_cast<void*>(static_cast<const void*>(Utf8.Get())), Utf8.Length());
				Progress->Flush();
			}
		};
		FLoadProblemCapture Capture;
		GLog->AddOutputDevice(&Capture);

		FAssetMoverWorkerReport Report;
		Report.Mode = Mode;
		int32 SinceGarbageCollection = 0;

		// A package that first loaded as a dependency of a load that logged problems may hold damaged values in memory, and
		// loading it again by name reuses them without logging anything. Such packages are deferred to a fresh process.
		TSet<FName> Tainted;
		TArray<FName> LoadedThisCall;
		const FDelegateHandle EndLoadHandle = FCoreUObjectDelegates::OnEndLoadPackage.AddLambda([&LoadedThisCall](const FEndLoadPackageContext& Context)
		{
			for (const UPackage* Loaded : Context.LoadedPackages)
			{
				if (Loaded)
				{
					LoadedThisCall.Add(Loaded->GetFName());
				}
			}
		});

		// Rehome: the first entry is the map. Its actor files (the rest of the list) load into it through the package
		// redirect, and saving each one records the map's new path. The map is rooted so garbage collection between
		// actors keeps it; it is not saved here.
		UPackage* RehomeMap = nullptr;
		if (bRehome)
		{
			const FString MapName = Packages.IsEmpty() ? FString() : Packages[0].TrimStartAndEnd();
			Packages.RemoveAt(0, Packages.IsEmpty() ? 0 : 1);

			FAssetMoverWorkerItem& MapItem = Report.Items.AddDefaulted_GetRef();
			MapItem.PackageName = MapName;
			WriteProgress(TEXT("START"), MapName);
			LoadedThisCall.Reset();
			Capture.Begin();
			RehomeMap = MapName.IsEmpty() ? nullptr : LoadPackage(nullptr, *MapName, LOAD_None);
			FAssetCompilingManager::Get().FinishAllCompilation();
			FDeferredMessageLog::Flush();
			MapItem.Messages = Capture.End();
			if (!RehomeMap)
			{
				MapItem.Result = TEXT("load_failed");
				++Report.Problems;
				Packages.Reset();
			}
			else if (MapItem.Messages.Num() > 0)
			{
				// Do not save actor files against a map load that emitted lost-data diagnostics or tainted dependencies.
				Tainted.Append(LoadedThisCall);
				MapItem.Result = TEXT("skipped_errors");
				MapItem.Messages.Append(DescribeMissingImports(RehomeMap));
				++Report.Problems;
				Packages.Reset();
			}
			else
			{
				MapItem.Result = TEXT("map_loaded");
				RehomeMap->AddToRoot();
			}
			WriteProgress(TEXT("DONE"), MapName);
		}

		for (const FString& Line : Packages)
		{
			const FString PackageName = Line.TrimStartAndEnd();
			if (PackageName.IsEmpty())
			{
				continue;
			}

			if (Tainted.Contains(FName(*PackageName)))
			{
				FAssetMoverWorkerItem& Deferred = Report.Items.AddDefaulted_GetRef();
				Deferred.PackageName = PackageName;
				Deferred.Result = TEXT("deferred");
				Deferred.Messages.Add(TEXT("It loaded earlier in this process as a dependency of a package whose load logged problems."));
				UE_LOG(LogAssetMover, Display, TEXT("deferred %s"), *PackageName);
				continue;
			}

			WriteProgress(TEXT("START"), PackageName);
			bool bItemFinished = true;
			ON_SCOPE_EXIT
			{
				if (bItemFinished)
				{
					WriteProgress(TEXT("DONE"), PackageName);
				}
			};

			FAssetMoverWorkerItem& Item = Report.Items.AddDefaulted_GetRef();
			Item.PackageName = PackageName;

			FString Filename;
			if (!FPackageName::DoesPackageExist(PackageName, &Filename))
			{
				Item.Result = TEXT("load_failed");
				Item.Messages.Add(TEXT("Package file not found."));
				++Report.Problems;
				continue;
			}
			Filename = FPaths::ConvertRelativePathToFull(Filename);
			FPackageReferences Before;
			FString IntegrityError;
			if (!ReadPackageReferences(Filename, PackageName, {}, Before, IntegrityError)
				|| !CheckPackageImports(Before, PackageName, IntegrityError))
			{
				Item.Result = TEXT("skipped_errors");
				Item.Messages.Add(MoveTemp(IntegrityError));
				++Report.Problems;
				continue;
			}

			LoadedThisCall.Reset();
			Capture.Begin();
			UPackage* Package = LoadPackage(nullptr, *PackageName, LOAD_None);
			FAssetCompilingManager::Get().FinishAllCompilation();
			// The loader queues some problems (such as objects it could not create) until loading ends; print them now,
			// while they can still be tied to this package.
			FDeferredMessageLog::Flush();
			Item.Messages = Capture.End();
			if (Item.Messages.Num() > 0)
			{
				Tainted.Append(LoadedThisCall);
			}

			bool bHasObjects = false;
			if (Package)
			{
				ForEachObjectWithPackage(Package, [&bHasObjects](UObject*) { bHasObjects = true; return false; });
			}
			const bool bIsMap = Filename.EndsWith(FPackageName::GetMapPackageExtension(), ESearchCase::IgnoreCase);

			if (!Package)
			{
				Item.Result = TEXT("load_failed");
				++Report.Problems;
			}
			else if (Item.Messages.Num() > 0)
			{
				Item.Result = TEXT("skipped_errors");
				Item.Messages.Append(DescribeMissingImports(Package));
				++Report.Problems;
			}
			else if (!bHasObjects)
			{
				// For example an actor whose Blueprint class the vendor did not ship: nothing in the package can be created.
				Item.Result = TEXT("nothing_loaded");
				Item.Messages = DescribeMissingImports(Package);
				if (Item.Messages.IsEmpty())
				{
					Item.Messages.Add(TEXT("Nothing in the package could be created."));
				}
				++Report.Problems;
			}
			else if (bActors)
			{
				CollectActorInventory(Package, PackageName, Capture, Item.ActorInventory);
				Item.Result = TEXT("loaded");
				++Report.Succeeded;
			}
			else if (!bSave)
			{
				// Both map checks always run: hidden actor files do not stop the visible actors from being loaded.
				FString HiddenActors;
				TArray<FString> ActorProblems;
				const bool bActorsVisible = !bIsMap || CheckMapActorsVisible(PackageName, HiddenActors);
				const bool bActorsLoaded = !bIsMap || LoadAllWorldPartitionActors(Package, Capture, ActorProblems);
				if (bActorsVisible && bActorsLoaded)
				{
					Item.Result = TEXT("loaded");
					++Report.Succeeded;
				}
				else
				{
					Item.Result = bActorsVisible ? TEXT("actors_failed") : TEXT("actors_hidden");
					if (!bActorsVisible)
					{
						Item.Messages.Add(HiddenActors);
					}
					Item.Messages.Append(ActorProblems);
					++Report.Problems;
				}
			}
			else
			{
				if (!SaveRoots.ContainsByPredicate([&Filename](const FString& Root) { return FPaths::IsUnderDirectory(Filename, Root); })
					|| !SnapshotPackage(Filename, Snapshot, IntegrityError))
				{
					Item.Result = TEXT("save_failed");
					Item.Messages.Add(IntegrityError.IsEmpty() ? TEXT("Package is outside the save roots.") : MoveTemp(IntegrityError));
					++Report.Problems;
					continue;
				}
				Capture.Begin();
				const bool bSaved = SavePackageHelper(Package, Filename, RF_Standalone, GWarn, SAVE_None);
				FDeferredMessageLog::Flush();
				TArray<FString> SaveMessages = Capture.End();
				FPackageReferences After;
				if (bSaved && SaveMessages.IsEmpty()
					&& ReadPackageReferences(Filename, PackageName, {}, After, IntegrityError)
					&& CheckPreservedReferences(Before, After, IntegrityError))
				{
					if (!IFileManager::Get().Delete(*(Snapshot / TEXT("filename.txt")), true))
					{
						bItemFinished = false;
						break;
					}
					Item.Result = TEXT("saved");
					++Report.Succeeded;
				}
				else
				{
					FString RestoreError;
					if (!RecoverPackageSnapshot(Snapshot, SaveRoots, RestoreError))
					{
						UE_LOG(LogAssetMover, Error, TEXT("Could not restore %s: %s"), *PackageName, *RestoreError);
						bItemFinished = false;
						break;
					}
					// Usually "no exports": the package's main object could not be created, for example an actor whose
					// Blueprint the vendor did not ship. The missing imports say why.
					Item.Result = TEXT("save_failed");
					Item.Messages.Append(SaveMessages);
					if (!IntegrityError.IsEmpty())
					{
						Item.Messages.Add(MoveTemp(IntegrityError));
					}
					Item.Messages.Append(DescribeMissingImports(Package));
					++Report.Problems;
				}
			}

			UE_LOG(LogAssetMover, Display, TEXT("%s %s"), *Item.Result, *PackageName);
			if (++SinceGarbageCollection >= 50)
			{
				FAssetCompilingManager::Get().FinishAllCompilation();
				CollectGarbage(RF_NoFlags);
				SinceGarbageCollection = 0;
			}
		}

		if (RehomeMap)
		{
			RehomeMap->RemoveFromRoot();
		}
		FCoreUObjectDelegates::OnEndLoadPackage.Remove(EndLoadHandle);
		GLog->RemoveOutputDevice(&Capture);
		if (Progress)
		{
			Progress->Close();
		}
		if (bSave && FPaths::FileExists(Snapshot / TEXT("filename.txt")))
		{
			// The parent will restore the incomplete save before the stage can advance.
			return 1;
		}

		if (!SaveJson(Report, ReportPath))
		{
			UE_LOG(LogAssetMover, Error, TEXT("Could not write the worker report %s."), *ReportPath);
			return 1;
		}
		UE_LOG(LogAssetMover, Display, TEXT("Worker %s finished: %d succeeded, %d with problems."), *Mode, Report.Succeeded, Report.Problems);
		return Report.Problems == 0 ? 0 : 1;
	}
}
