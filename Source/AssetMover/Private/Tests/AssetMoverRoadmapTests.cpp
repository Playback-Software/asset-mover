#include "AssetMoverBaseline.h"
#include "AssetMoverBatchPlan.h"
#include "AssetMoverCore.h"
#include "AssetMoverDiskSpace.h"
#include "AssetMoverPipeline.h"
#include "AssetMoverPortability.h"
#include "AssetMoverRetry.h"
#include "AssetMoverTypes.h"
#include "AssetMoverUpdateReview.h"
#include "AssetMoverWriteAccess.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "JsonObjectConverter.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	/** A folder under Saved/AssetMover/Tests that a test owns and removes. */
	FString MakeRoadmapTestFolder(const TCHAR* Name)
	{
		const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / FString::Printf(TEXT("%s-%s"), Name, *FGuid::NewGuid().ToString(EGuidFormats::Digits)));
		IFileManager::Get().MakeDirectory(*Root, true);
		return Root;
	}

	FAssetMoverBackupFile MakeEntry(const TCHAR* Path, int64 Size, const TCHAR* Hash)
	{
		FAssetMoverBackupFile File;
		File.RelativePath = Path;
		File.Size = Size;
		File.Hash = Hash;
		return File;
	}

	FAssetMoverMapActorInventory MakeInventory(bool bApplicable, bool bComplete)
	{
		FAssetMoverMapActorInventory Inventory;
		Inventory.bApplicable = bApplicable;
		Inventory.bComplete = bComplete;
		return Inventory;
	}

	void AddActor(FAssetMoverMapActorInventory& Inventory, const TCHAR* Guid, const TCHAR* Package, bool bVisible = true, bool bLoadable = true)
	{
		FAssetMoverActorIdentity& Actor = Inventory.Actors.AddDefaulted_GetRef();
		Actor.Guid = Guid;
		Actor.ActorPackage = Package;
		Actor.Label = Package;
		Actor.ClassName = TEXT("StaticMeshActor");
		Actor.bVisible = bVisible;
		Actor.bLoadable = bLoadable;
	}

	FString HashFileText(const FString& Path)
	{
		TArray<uint8> Bytes;
		FFileHelper::LoadFileToArray(Bytes, *Path);
		return FMD5::HashBytes(Bytes.GetData(), Bytes.Num());
	}
}

// Portability ---------------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverPortabilityTest, "AssetMover.Roadmap.Portability", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverPortabilityTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover::Portability;

	TestTrue(TEXT("CON is reserved"), IsWindowsReservedName(TEXT("CON")));
	TestTrue(TEXT("con.txt is reserved"), IsWindowsReservedName(TEXT("con.txt")));
	TestTrue(TEXT("Aux.tar.gz is reserved"), IsWindowsReservedName(TEXT("Aux.tar.gz")));
	TestTrue(TEXT("COM1 is reserved"), IsWindowsReservedName(TEXT("COM1")));
	TestTrue(TEXT("lpt9.uasset is reserved"), IsWindowsReservedName(TEXT("lpt9.uasset")));
	TestFalse(TEXT("COM0 is not reserved"), IsWindowsReservedName(TEXT("COM0")));
	TestFalse(TEXT("Console is not reserved"), IsWindowsReservedName(TEXT("Console")));
	TestFalse(TEXT("NULL is not reserved"), IsWindowsReservedName(TEXT("NULLS")));

	TCHAR Invalid = 0;
	TestTrue(TEXT("a colon is invalid"), FindWindowsInvalidChar(TEXT("a:b.uasset"), Invalid) && Invalid == TEXT(':'));
	TestTrue(TEXT("a question mark is invalid"), FindWindowsInvalidChar(TEXT("what?.uasset"), Invalid));
	TestTrue(TEXT("a control character is invalid"), FindWindowsInvalidChar(FString::Printf(TEXT("a%cb"), static_cast<TCHAR>(7)), Invalid));
	TestFalse(TEXT("an ordinary name is valid"), FindWindowsInvalidChar(TEXT("Rock_01.uasset"), Invalid));
	TestTrue(TEXT("a trailing period is stripped by Windows"), HasTrailingSpaceOrPeriod(TEXT("Rock.")));
	TestTrue(TEXT("a trailing space is stripped by Windows"), HasTrailingSpaceOrPeriod(TEXT("Rock ")));
	TestFalse(TEXT(".. is not a name"), HasTrailingSpaceOrPeriod(TEXT("..")));

	const FRules Windows = ResolveRules(EAssetMoverPortabilityTarget::Win64);
	const FRules Linux = ResolveRules(EAssetMoverPortabilityTarget::Linux);
	const FRules Both = ResolveRules(EAssetMoverPortabilityTarget::Both);
	TestTrue(TEXT("Win64 applies Windows rules only"), Windows.bWindows && !Windows.bLinux);
	TestTrue(TEXT("Linux applies Linux rules only"), !Linux.bWindows && Linux.bLinux);
	TestTrue(TEXT("Both applies both"), Both.bWindows && Both.bLinux);
	const FRules Native = ResolveRules(EAssetMoverPortabilityTarget::Native);
	TestTrue(TEXT("Native is exactly one platform"), Native.bWindows != Native.bLinux);

	EAssetMoverPortabilityTarget Parsed = EAssetMoverPortabilityTarget::Native;
	TestTrue(TEXT("win64 parses in any case"), TryParseTarget(TEXT("WIN64"), Parsed) && Parsed == EAssetMoverPortabilityTarget::Win64);
	TestTrue(TEXT("both parses"), TryParseTarget(TEXT("Both"), Parsed) && Parsed == EAssetMoverPortabilityTarget::Both);
	TestFalse(TEXT("an unknown target is refused"), TryParseTarget(TEXT("mac"), Parsed));

	// Names: only the Windows target blocks them; the original spelling is what is reported.
	{
		FResult OnWindows;
		CheckPathSegments(TEXT("Meshes/aux/Rock.uasset"), Windows, OnWindows);
		TestTrue(TEXT("a folder named aux blocks on Windows"), OnWindows.HasBlocking());
		FResult OnLinux;
		CheckPathSegments(TEXT("Meshes/aux/Rock.uasset"), Linux, OnLinux);
		TestFalse(TEXT("the same folder is fine on Linux"), OnLinux.HasBlocking());
		FResult Long;
		CheckPathSegments(FString::ChrN(300, TEXT('a')) + TEXT(".uasset"), Linux, Long);
		TestTrue(TEXT("a 300 character name blocks on Linux"), Long.HasBlocking());
	}

	// Case collisions: files, and folders (reported once, at the shallowest folder).
	{
		FResult Result;
		FindCaseCollisions(TEXT("content"), { TEXT("Rocks/Rock.uasset"), TEXT("Rocks/rock.uasset"), TEXT("Trees/Oak.uasset") }, Windows, Result);
		TestEqual(TEXT("one colliding pair"), Result.Findings.Num(), 1);
		TestTrue(TEXT("the collision blocks"), Result.HasBlocking());

		FResult Folders;
		FindCaseCollisions(TEXT("content"), { TEXT("Props/A.uasset"), TEXT("props/A.uasset"), TEXT("Props/B.uasset") }, Windows, Folders);
		TestEqual(TEXT("two folders that differ in case are one finding, not one per file"), Folders.Findings.Num(), 1);

		FResult OnLinux;
		FindCaseCollisions(TEXT("content"), { TEXT("Rocks/Rock.uasset"), TEXT("Rocks/rock.uasset") }, Linux, OnLinux);
		TestEqual(TEXT("two files that differ only in case are legal on Linux"), OnLinux.Findings.Num(), 0);
		FResult Clean;
		FindCaseCollisions(TEXT("content"), { TEXT("A/b.uasset"), TEXT("A/c.uasset") }, Both, Clean);
		TestEqual(TEXT("distinct names do not collide"), Clean.Findings.Num(), 0);
	}

	// Lengths: generated paths are measured from the strings, and strict turns the warning into a block.
	{
		FInputs Inputs;
		Inputs.DestinationContentPath = TEXT("/Game/ThirdParty/Pack");
		Inputs.BackupRoot = TEXT("/backups/job1");
		Inputs.JobDir = TEXT("/project/Saved/AssetMover/Jobs/job1");
		FPathGroup Content;
		Content.Label = TEXT("content");
		Content.DestinationRoot = TEXT("/project/Content/ThirdParty/Pack");
		Content.BackupSubdir = TEXT("Source");
		Content.RelativePaths = { TEXT("Maps/Level.umap"), TEXT("Meshes/") + FString::ChrN(120, TEXT('x')) + TEXT(".uasset") };
		Inputs.Groups.Add(Content);
		FPathGroup Actors;
		Actors.Label = TEXT("actor files");
		Actors.DestinationRoot = TEXT("/project/Content/__ExternalActors__/ThirdParty/Pack");
		Actors.BackupSubdir = TEXT("ExternalActors");
		Actors.RelativePaths = { TEXT("Maps/Level/A/BC/ABCDEF.uasset") };
		Inputs.Groups.Add(Actors);

		const FResult Relaxed = Analyze(Inputs, EAssetMoverPortabilityTarget::Linux, FBudget{ 100, false });
		TestFalse(TEXT("a path over the budget only warns by default"), Relaxed.HasBlocking());
		TestTrue(TEXT("a long staging, backup or destination path is reported"), Relaxed.Findings.Num() >= 2);
		const FResult Strict = Analyze(Inputs, EAssetMoverPortabilityTarget::Linux, FBudget{ 100, true });
		TestTrue(TEXT("strict makes the same paths block"), Strict.HasBlocking());
		const FResult Roomy = Analyze(Inputs, EAssetMoverPortabilityTarget::Linux, FBudget{ 1000, true });
		TestEqual(TEXT("nothing is over a roomy budget"), Roomy.Findings.Num(), 0);

		// The snapshot of a map holds its actor files under a flat folder named after the map.
		TestEqual(TEXT("snapshot folder names flatten the map path"), GetSnapshotFolderName(TEXT("Maps/Level")), FString(TEXT("Maps~Level")));
		FInputs Snapshots = Inputs;
		Snapshots.Groups[0].RelativePaths = { TEXT("Maps/Level.umap") };
		Snapshots.Groups[0].DestinationRoot = TEXT("/p");
		Snapshots.Groups[1].DestinationRoot = TEXT("/p");
		Snapshots.BackupRoot.Reset();
		Snapshots.JobDir = TEXT("/project/Saved/AssetMover/Jobs/") + FString::ChrN(60, TEXT('j'));
		const FResult SnapshotResult = Analyze(Snapshots, EAssetMoverPortabilityTarget::Linux, FBudget{ 120, false });
		const bool bSnapshotReported = SnapshotResult.Findings.ContainsByPredicate([](const FFinding& Finding) { return Finding.Message.Contains(TEXT("snapshot path")); });
		TestTrue(TEXT("an actor file's snapshot path is measured"), bSnapshotReported);
	}

	// A reserved name in the destination's own folders is found too.
	{
		FInputs Inputs;
		Inputs.DestinationContentPath = TEXT("/Game/ThirdParty/Nul/Pack");
		const FResult Result = Analyze(Inputs, EAssetMoverPortabilityTarget::Win64, FBudget());
		TestTrue(TEXT("a destination folder named Nul blocks on Windows"), Result.HasBlocking());
		TestFalse(TEXT("and does not on Linux"), Analyze(Inputs, EAssetMoverPortabilityTarget::Linux, FBudget()).HasBlocking());
	}
	return true;
}

// Local modification baseline -----------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverBaselineTest, "AssetMover.Roadmap.LocalChangeBaseline", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverBaselineTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	using namespace AssetMover::Baseline;

	// Pure diffing.
	FAssetMoverBackupManifest Before;
	Before.Files = { MakeEntry(TEXT("Content/A.uasset"), 10, TEXT("aa")), MakeEntry(TEXT("Content/B.uasset"), 20, TEXT("bb")), MakeEntry(TEXT("ExternalActors/X.uasset"), 5, TEXT("xx")) };
	FAssetMoverBackupManifest Now;
	Now.Files = { MakeEntry(TEXT("Content/A.uasset"), 10, TEXT("AA")), MakeEntry(TEXT("Content/B.uasset"), 21, TEXT("bb")), MakeEntry(TEXT("Content/New.uasset"), 1, TEXT("nn")) };
	const FChangeSet Changes = Diff(Before, Now);
	TestEqual(TEXT("a changed size is modified"), Changes.Modified, TArray<FString>({ TEXT("Content/B.uasset") }));
	TestEqual(TEXT("a hash that differs only in case is the same file"), Changes.Modified.Num(), 1);
	TestEqual(TEXT("a new file is added"), Changes.Added, TArray<FString>({ TEXT("Content/New.uasset") }));
	TestEqual(TEXT("a missing file is deleted"), Changes.Deleted, TArray<FString>({ TEXT("ExternalActors/X.uasset") }));
	TestFalse(TEXT("identical manifests have no changes"), Diff(Before, Before).HasChanges());

	FAssetMoverBackupManifest Valid = Before;
	Valid.Kind = TEXT("destination-baseline");
	Valid.JobId = TEXT("job1");
	Valid.CanonicalDestination = TEXT("/proj/Content/Pack");
	FString Note;
	TestTrue(TEXT("a baseline for this folder is valid"), Judge(Valid, TEXT("/proj/Content/Pack"), Note) == EState::Valid);
	TestTrue(TEXT("a baseline for another folder is stale"), Judge(Valid, TEXT("/proj/Content/Other"), Note) == EState::Stale);
	FAssetMoverBackupManifest WrongKind = Valid;
	WrongKind.Kind.Reset();
	TestTrue(TEXT("a backup manifest is not a baseline"), Judge(WrongKind, TEXT("/proj/Content/Pack"), Note) == EState::Stale);
	FAssetMoverBackupManifest Empty = Valid;
	Empty.Files.Reset();
	TestTrue(TEXT("a baseline with no files is stale"), Judge(Empty, TEXT("/proj/Content/Pack"), Note) == EState::Stale);

	// Policy: changes warn or block; unknown never blocks; Allow clears everything.
	FAssetMoverPreview Changed;
	Changed.LocalChangesState = TEXT("changes");
	Changed.LocallyModified = { TEXT("Content/B.uasset") };
	FAssetMoverPreview Unknown;
	Unknown.LocalChangesState = TEXT("unknown");
	Unknown.LocalChangesNote = TEXT("no baseline.");
	FString Message;
	TestTrue(TEXT("Warn warns on changes"), Decide(Changed, EAssetMoverLocalChangesPolicy::Warn, Message) == EVerdict::Warn && !Message.IsEmpty());
	TestTrue(TEXT("Block blocks on changes"), Decide(Changed, EAssetMoverLocalChangesPolicy::Block, Message) == EVerdict::Block);
	TestTrue(TEXT("Allow clears changes"), Decide(Changed, EAssetMoverLocalChangesPolicy::Allow, Message) == EVerdict::Clear);
	TestTrue(TEXT("a missing baseline only warns, even under Block"), Decide(Unknown, EAssetMoverLocalChangesPolicy::Block, Message) == EVerdict::Warn);
	FAssetMoverPreview None;
	None.LocalChangesState = TEXT("none");
	TestTrue(TEXT("no changes is clear"), Decide(None, EAssetMoverLocalChangesPolicy::Block, Message) == EVerdict::Clear);

	// Capture, compare and restore on real files, keyed by a folder that exists only for this test.
	const FString Root = MakeRoadmapTestFolder(TEXT("Baseline"));
	const FString Content = Root / TEXT("Content");
	const FString Actors = Root / TEXT("Actors");
	const FString Objects = Root / TEXT("Objects");
	const FString JobDirA = Root / TEXT("JobA");
	const FString JobDirB = Root / TEXT("JobB");
	IFileManager::Get().MakeDirectory(*Content, true);
	IFileManager::Get().MakeDirectory(*JobDirA, true);
	IFileManager::Get().MakeDirectory(*JobDirB, true);
	FFileHelper::SaveStringToFile(TEXT("one"), *(Content / TEXT("A.uasset")));
	FFileHelper::SaveStringToFile(TEXT("two"), *(Content / TEXT("B.uasset")));
	const FString Canonical = CanonicalProjectPath(Content);
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Root, false, true);
		IFileManager::Get().DeleteDirectory(*FPaths::GetPath(GetBaselinePath(Canonical)), false, true);
	};
	const auto Folders = MakeFolders(Content, Actors, Objects);

	FAssetMoverJob JobA;
	JobA.JobId = TEXT("baseline-a");
	JobA.Destination = TEXT("/Game/ThirdParty/BaselineTest");
	FAssetMoverJob JobB = JobA;
	JobB.JobId = TEXT("baseline-b");
	int32 Files = 0;
	FString Error;
	TestTrue(TEXT("the first capture works"), Capture(JobA, Canonical, Folders, JobDirA, Files, Error));
	TestEqual(TEXT("it covers both files"), Files, 2);
	TestTrue(TEXT("with nothing before it, that is recorded"), FPaths::FileExists(JobDirA / TEXT("baseline-previous-none.txt")));

	FAssetMoverPreview Compared;
	TestTrue(TEXT("compare reads the folders"), Compare(Canonical, Folders, Compared, Error));
	TestEqual(TEXT("an untouched destination has no local changes"), Compared.LocalChangesState, FString(TEXT("none")));

	FFileHelper::SaveStringToFile(TEXT("edited"), *(Content / TEXT("A.uasset")));
	FFileHelper::SaveStringToFile(TEXT("added"), *(Content / TEXT("C.uasset")));
	IFileManager::Get().Delete(*(Content / TEXT("B.uasset")));
	TestTrue(TEXT("compare reads the changed folders"), Compare(Canonical, Folders, Compared, Error));
	TestEqual(TEXT("a changed state"), Compared.LocalChangesState, FString(TEXT("changes")));
	TestEqual(TEXT("modified"), Compared.LocallyModified, TArray<FString>({ TEXT("Content/A.uasset") }));
	TestEqual(TEXT("added"), Compared.LocallyAdded, TArray<FString>({ TEXT("Content/C.uasset") }));
	TestEqual(TEXT("deleted"), Compared.LocallyDeleted, TArray<FString>({ TEXT("Content/B.uasset") }));

	FAssetMoverPreview Elsewhere;
	TestTrue(TEXT("compare against a folder with no baseline works"), Compare(Canonical + TEXT("-other"), Folders, Elsewhere, Error));
	TestEqual(TEXT("a destination nobody recorded is unknown, not clean"), Elsewhere.LocalChangesState, FString(TEXT("unknown")));

	// A second job replaces the baseline and keeps the first for its rollback; capturing again (a retry) keeps what it saved.
	TestTrue(TEXT("the second capture works"), Capture(JobB, Canonical, Folders, JobDirB, Files, Error));
	TestTrue(TEXT("the baseline it replaced is kept for a rollback"), FPaths::FileExists(JobDirB / TEXT("baseline-previous.json")));
	const FString KeptHash = HashFileText(JobDirB / TEXT("baseline-previous.json"));
	TestTrue(TEXT("a retry captures again"), Capture(JobB, Canonical, Folders, JobDirB, Files, Error));
	TestEqual(TEXT("and still keeps the first job's baseline, not its own"), HashFileText(JobDirB / TEXT("baseline-previous.json")), KeptHash);

	FAssetMoverBackupManifest Current;
	FString LoadNote;
	TestTrue(TEXT("the current baseline is job B's"), Load(Canonical, Current, LoadNote) == EState::Valid && Current.JobId == TEXT("baseline-b"));
	TestTrue(TEXT("rolling back job A while B is current changes nothing"), RestoreAfterRollback(JobA.JobId, Canonical, JobDirA, Error));
	Load(Canonical, Current, LoadNote);
	TestEqual(TEXT("job B's baseline is still there"), Current.JobId, FString(TEXT("baseline-b")));
	TestTrue(TEXT("rolling back job B puts job A's baseline back"), RestoreAfterRollback(JobB.JobId, Canonical, JobDirB, Error));
	Load(Canonical, Current, LoadNote);
	TestEqual(TEXT("job A's baseline is current again"), Current.JobId, FString(TEXT("baseline-a")));
	TestFalse(TEXT("the kept copy is consumed"), FPaths::FileExists(JobDirB / TEXT("baseline-previous.json")));
	TestTrue(TEXT("rolling back job A, which had nothing before it, removes the baseline"), RestoreAfterRollback(JobA.JobId, Canonical, JobDirA, Error));
	TestTrue(TEXT("so none is recorded"), Load(Canonical, Current, LoadNote) == EState::Missing);
	return true;
}

// Deep compare --------------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverDeepCompareTest, "AssetMover.Roadmap.DeepCompare", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverDeepCompareTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover::DeepCompare;
	auto Shape = [](std::initializer_list<TPair<FString, FString>> Exports)
	{
		FPackageShape Result;
		Result.bReadable = true;
		for (const TPair<FString, FString>& Export : Exports)
		{
			Result.Exports.Add(Export.Key, Export.Value);
		}
		return Result;
	};
	const FString Mesh = TEXT("/Script/Engine.StaticMesh");
	const FString Material = TEXT("/Script/Engine.Material");

	TestTrue(TEXT("an asset is top level"), IsTopLevelObject(TEXT("/Game/P/Rock.Rock")));
	TestFalse(TEXT("a level actor is not"), IsTopLevelObject(TEXT("/Game/P/Map.Map:PersistentLevel.Actor_1")));

	// Removed, class changed, renamed (one removed and one new of the same class), and an ambiguous pair that stays removed.
	{
		FOutcome Outcome;
		ClassifyPackage(TEXT("/Game/P/Rock"),
			Shape({ { TEXT("/Game/P/Rock.Rock"), Mesh }, { TEXT("/Game/P/Rock.Rock_Old"), Mesh }, { TEXT("/Game/P/Rock.Surface"), Material } }),
			Shape({ { TEXT("/Game/P/Rock.Rock"), Material }, { TEXT("/Game/P/Rock.Rock_New"), Mesh }, { TEXT("/Game/P/Rock.Surface"), Material } }), Outcome);
		TestEqual(TEXT("a top-level class change"), Outcome.ChangedClasses.Num(), 1);
		TestTrue(TEXT("it names both classes"), Outcome.ChangedClasses[0].Contains(TEXT("StaticMesh")) && Outcome.ChangedClasses[0].Contains(TEXT("Material")));
		TestEqual(TEXT("a one-for-one swap of the same class reads as a rename"), Outcome.Renamed.Num(), 1);
		TestTrue(TEXT("the rename names both objects"), Outcome.Renamed[0].Contains(TEXT("Rock_Old")) && Outcome.Renamed[0].Contains(TEXT("Rock_New")));
		TestEqual(TEXT("so nothing is reported removed"), Outcome.Removed.Num(), 0);
		TestTrue(TEXT("the changed and renamed objects are affected, the untouched one is not"),
			Outcome.Affected.Contains(TEXT("/game/p/rock.rock")) && Outcome.Affected.Contains(TEXT("/game/p/rock.rock_old")) && !Outcome.Affected.Contains(TEXT("/game/p/rock.surface")));
	}
	{
		FOutcome Outcome;
		ClassifyPackage(TEXT("/Game/P/Pair"),
			Shape({ { TEXT("/Game/P/Pair.A"), Mesh }, { TEXT("/Game/P/Pair.B"), Mesh } }),
			Shape({ { TEXT("/Game/P/Pair.C"), Mesh } }), Outcome);
		TestEqual(TEXT("two objects gone and one new is not guessed to be a rename"), Outcome.Renamed.Num(), 0);
		TestEqual(TEXT("both are removed"), Outcome.Removed.Num(), 2);
	}
	{
		FOutcome Outcome;
		ClassifyPackage(TEXT("/Game/P/Same"), Shape({ { TEXT("/Game/P/Same.Same"), Mesh } }), Shape({ { TEXT("/game/p/same.same"), Mesh } }), Outcome);
		TestEqual(TEXT("object paths compare without regard to case"), Outcome.Removed.Num() + Outcome.Renamed.Num() + Outcome.ChangedClasses.Num(), 0);
	}
	{
		FOutcome Outcome;
		FPackageShape Unreadable;
		ClassifyPackage(TEXT("/Game/P/Broken"), Shape({ { TEXT("/Game/P/Broken.Broken"), Mesh } }), Unreadable, Outcome);
		TestEqual(TEXT("an unreadable package is listed, not skipped"), Outcome.Unreadable.Num(), 1);
		TestTrue(TEXT("and says which side"), Outcome.Unreadable[0].Contains(TEXT("incoming")));
		TestEqual(TEXT("nothing else is concluded from it"), Outcome.Removed.Num() + Outcome.Affected.Num(), 0);
	}

	// Who still uses what changed.
	{
		FOutcome Outcome;
		Outcome.Affected.Add(TEXT("/Game/P/Rock.Rock_Old"));
		Outcome.Affected.Add(TEXT("/game/p/rock.gone"));
		TMap<FString, TArray<FString>> Imports;
		Imports.Add(TEXT("/Game/Level/Map"), { TEXT("/game/p/rock.rock_old"), TEXT("/Game/Other/Thing.Thing") });
		Imports.Add(TEXT("/Game/Level/Prop"), { TEXT("/Game/P/Rock.Rock_Old:Component") });
		Imports.Add(TEXT("/Game/Level/Clean"), { TEXT("/Game/P/Rock.Rock") });
		TArray<FString> Importers, Objects;
		FindImporters(Outcome, Imports, Importers, Objects);
		TestEqual(TEXT("two packages import an affected object"), Importers.Num(), 2);
		TestTrue(TEXT("a sub-object import counts"), Importers.ContainsByPredicate([](const FString& Line) { return Line.StartsWith(TEXT("/Game/Level/Prop")); }));
		TestEqual(TEXT("only objects that are still imported are listed"), Objects, TArray<FString>({ TEXT("/Game/P/Rock.Rock_Old") }));
		TestTrue(TEXT("and as the pack spells them"), Objects.Num() == 1 && Objects[0].Equals(TEXT("/Game/P/Rock.Rock_Old"), ESearchCase::CaseSensitive));
	}
	return true;
}

// Batch planning ------------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverBatchPlanTest, "AssetMover.Roadmap.BatchPlan", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverBatchPlanTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover::BatchPlan;
	auto MakeJob = [](const TCHAR* Source, const TCHAR* Destination, bool bReplace = false)
	{
		FAssetMoverJob Job;
		Job.Source = Source;
		Job.Destination = Destination;
		Job.bReplaceExisting = bReplace;
		Job.bBackup = true;
		return Job;
	};
	TSet<FString> Existing;
	for (const TCHAR* Root : { TEXT("/Game/A"), TEXT("/Game/B"), TEXT("/Game/C"), TEXT("/Game/ThirdParty/Old") })
	{
		Existing.Add(FString(Root).ToLower());
	}
	FWorld World;
	World.ValidateJob = [](const FAssetMoverJob&) { return FString(); };
	World.BaseExists = [&Existing](const FString& Path) { return Existing.Contains(Path.ToLower()); };
	World.BaseBytes = [](const FString& Path) { return Path.StartsWith(TEXT("/Game/__")) ? 0ll : 100ll; };

	// A clean plan, and the virtual layout it builds.
	{
		const TArray<FAssetMoverJob> Jobs = { MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/A")), MakeJob(TEXT("/Game/B"), TEXT("/Game/ThirdParty/B")) };
		const FAssetMoverBatchPlan Plan = Simulate(Jobs, World);
		TestTrue(TEXT("two independent moves can run"), Plan.bCanRun);
		TestEqual(TEXT("each job is planned"), Plan.Jobs.Num(), 2);
		TestEqual(TEXT("the size of the source is counted"), Plan.Jobs[0].SourceBytes, 100ll);
		TestTrue(TEXT("job 1's destination exists after it, not before"), !ExistsBefore(Jobs, 0, TEXT("/Game/ThirdParty/A"), 0, World) && ExistsBefore(Jobs, 1, TEXT("/Game/ThirdParty/A"), 0, World));
		TestTrue(TEXT("its source is gone after it"), ExistsBefore(Jobs, 0, TEXT("/Game/A"), 0, World) && !ExistsBefore(Jobs, 1, TEXT("/Game/A"), 0, World));
		TestEqual(TEXT("bytes follow the content to its new place"), BytesBefore(Jobs, 1, TEXT("/Game/ThirdParty/A"), 0, World), 100ll);
	}
	// A source an earlier job consumed.
	{
		const FAssetMoverBatchPlan Plan = Simulate({ MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/A")), MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/A2")) }, World);
		TestFalse(TEXT("moving a folder twice is a conflict"), Plan.bCanRun);
		TestTrue(TEXT("it says which job took it"), Plan.Conflicts.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("moved away by job 1")); }));
	}
	// A source created by an earlier job is fine (A -> X, then X -> Y), except that the second redirect would chain.
	{
		const FAssetMoverBatchPlan Plan = Simulate({ MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/A")), MakeJob(TEXT("/Game/ThirdParty/A"), TEXT("/Game/ThirdParty/Final")) }, World);
		TestFalse(TEXT("moving what an earlier job moved is a redirect chain"), Plan.bCanRun);
		TestTrue(TEXT("and the source is found there"), !Plan.Conflicts.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("does not exist")); }));
	}
	// Duplicate and nested destinations.
	{
		const FAssetMoverBatchPlan Same = Simulate({ MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/Pack")), MakeJob(TEXT("/Game/B"), TEXT("/Game/ThirdParty/pack")) }, World);
		TestTrue(TEXT("two jobs into one destination (any case) conflict"), Same.Conflicts.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("same destination")); }));
		const FAssetMoverBatchPlan Nested = Simulate({ MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/Pack")), MakeJob(TEXT("/Game/B"), TEXT("/Game/ThirdParty/Pack/Inner")) }, World);
		TestTrue(TEXT("a destination inside another job's destination conflicts"), Nested.Conflicts.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("nested")); }));
	}
	// Destination that exists, replace without anything to replace, replace without a backup.
	{
		const FAssetMoverBatchPlan Plan = Simulate({ MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/Old")), MakeJob(TEXT("/Game/B"), TEXT("/Game/ThirdParty/Fresh"), true) }, World);
		TestTrue(TEXT("an existing destination needs Replace"), Plan.Conflicts.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("already exists")); }));
		TestTrue(TEXT("Replace with nothing there only warns"), Plan.Warnings.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("nothing exists")); }));
		FAssetMoverJob NoBackup = MakeJob(TEXT("/Game/C"), TEXT("/Game/ThirdParty/Old"), true);
		NoBackup.bBackup = false;
		TestTrue(TEXT("Replace without a backup conflicts"), !Simulate({ NoBackup }, World).bCanRun);
		const FAssetMoverBatchPlan Replaced = Simulate({ MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/Old"), true) }, World);
		TestTrue(TEXT("Replace of an existing folder plans cleanly"), Replaced.bCanRun);
		TestEqual(TEXT("and counts what it replaces"), Replaced.Jobs[0].ReplacedBytes, 100ll);
	}
	// A replace removes packages another job's assets import.
	{
		FWorld Linked = World;
		Linked.ListPackages = [](const FString& Path) -> TArray<FString>
		{
			if (Path == TEXT("/Game/A")) { return { TEXT("/Game/A/Kept") }; }
			if (Path == TEXT("/Game/ThirdParty/Old")) { return { TEXT("/Game/ThirdParty/Old/Kept"), TEXT("/Game/ThirdParty/Old/Dropped") }; }
			if (Path == TEXT("/Game/B")) { return { TEXT("/Game/B/Prop") }; }
			return {};
		};
		Linked.GetImports = [](const FString& Package) -> TArray<FString>
		{
			return Package == TEXT("/Game/B/Prop") ? TArray<FString>{ TEXT("/Game/ThirdParty/Old/Dropped") } : TArray<FString>();
		};
		const FAssetMoverBatchPlan Plan = Simulate({ MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/Old"), true), MakeJob(TEXT("/Game/B"), TEXT("/Game/ThirdParty/B")) }, Linked);
		TestTrue(TEXT("a cross-pack reference to a removed package is a warning, not a conflict"), Plan.bCanRun && Plan.Warnings.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("Dropped")); }));
		TestEqual(TEXT("it is attached to the job whose asset has the reference"), Plan.Jobs[1].Status, FString(TEXT("warning")));
	}
	// The default validation refuses a path outside the project's content.
	{
		FWorld Strict;
		Strict.BaseExists = World.BaseExists;
		const FAssetMoverBatchPlan Plan = Simulate({ MakeJob(TEXT("/Engine/Basic"), TEXT("/Game/ThirdParty/E")) }, Strict);
		TestFalse(TEXT("engine content cannot be planned for a move"), Plan.bCanRun);
	}
	TestTrue(TEXT("the summary says what was found"), RenderSummary(Simulate({ MakeJob(TEXT("/Game/A"), TEXT("/Game/ThirdParty/A")) }, World)).Contains(TEXT("No conflicts")));
	return true;
}

// Disk space ----------------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverDiskSpaceTest, "AssetMover.Roadmap.DiskSpacePeak", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverDiskSpaceTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover::DiskSpace;
	constexpr int64 GB = 1024ll * 1024ll * 1024ll;
	auto Demand = [](const TCHAR* Volume, int64 Peak, int64 Net)
	{
		FDemand Result;
		Result.Path = FString(TEXT("/")) + Volume;
		Result.Volume = Volume;
		Result.PeakBytes = Peak;
		Result.NetBytes = Net;
		return Result;
	};
	auto Phase = [](const TCHAR* Name, std::initializer_list<FDemand> Demands)
	{
		FPhase Result;
		Result.Name = Name;
		Result.Demands = Demands;
		return Result;
	};
	const TMap<FString, int64> Free = { { TEXT("/D"), 100 * GB }, { TEXT("/C"), 30 * GB } };
	auto FreeOf = [&Free](const FString& Path) { const int64* Value = Free.Find(Path); return Value ? *Value : -1ll; };

	// Backup on D (10 GB), cross-volume move from C to D (6 GB), and a snapshot on C.
	{
		const TArray<FPhase> Phases = { Phase(TEXT("Backup"), { Demand(TEXT("D"), 10 * GB, 10 * GB) }),
			Phase(TEXT("Move"), { Demand(TEXT("D"), 6 * GB, 6 * GB), Demand(TEXT("C"), 0, -6 * GB) }),
			Phase(TEXT("ResaveMaps"), { Demand(TEXT("C"), 2 * GB, 0) }) };
		const TArray<FAssetMoverSpaceForecast> Forecast = AssetMover::DiskSpace::Forecast(Phases, FreeOf, 5 * GB);
		TestEqual(TEXT("two volumes"), Forecast.Num(), 2);
		TestEqual(TEXT("D peaks with the backup plus the staged copy"), Forecast[0].PeakBytes, 16 * GB);
		TestEqual(TEXT("at the move"), Forecast[0].PeakPhase, FString(TEXT("Move")));
		TestEqual(TEXT("C needs no extra space: the move frees more than its snapshot takes"), Forecast[1].PeakBytes, 0ll);
		const TArray<FPhase> SnapshotFirst = { Phase(TEXT("ResaveMaps"), { Demand(TEXT("C"), 2 * GB, 0) }), Phase(TEXT("Move"), { Demand(TEXT("C"), 0, -6 * GB) }) };
		TestEqual(TEXT("a snapshot taken before space is freed does count"), AssetMover::DiskSpace::Forecast(SnapshotFirst, FreeOf, 0)[0].PeakBytes, 2 * GB);
		TestTrue(TEXT("both fit with the reserve"), Forecast[0].bSufficient && Forecast[1].bSufficient);
		const TArray<FAssetMoverSpaceForecast> Tight = AssetMover::DiskSpace::Forecast(Phases, FreeOf, 90 * GB);
		TestFalse(TEXT("the reserve can make a volume too small"), Tight[0].bSufficient);
		TestEqual(TEXT("the reserve is reported"), Tight[0].ReserveBytes, 90 * GB);
	}
	// A replace frees the old destination before the copy lands, so the space is reused, not counted twice.
	{
		const TArray<FPhase> Phases = { Phase(TEXT("Backup"), { Demand(TEXT("C"), 12 * GB, 12 * GB) }),
			Phase(TEXT("ClearDestination"), { Demand(TEXT("C"), 0, -4 * GB) }),
			Phase(TEXT("Move"), { Demand(TEXT("C"), 0, 0) }) };
		const TArray<FAssetMoverSpaceForecast> Forecast = AssetMover::DiskSpace::Forecast(Phases, FreeOf, 0);
		TestEqual(TEXT("the backup is the peak; the cleared destination is not subtracted from it"), Forecast[0].PeakBytes, 12 * GB);
		const TArray<FPhase> After = { Phase(TEXT("Clear"), { Demand(TEXT("C"), 0, -4 * GB) }), Phase(TEXT("Stage"), { Demand(TEXT("C"), 5 * GB, 5 * GB) }) };
		TestEqual(TEXT("space freed by an earlier step lowers a later peak"), AssetMover::DiskSpace::Forecast(After, FreeOf, 0)[0].PeakBytes, 1 * GB);
	}
	// Unknown free space is sufficient and says so.
	{
		const TArray<FPhase> Phases = { Phase(TEXT("Backup"), { Demand(TEXT("Z"), 1 * GB, 1 * GB) }) };
		const TArray<FAssetMoverSpaceForecast> Forecast = AssetMover::DiskSpace::Forecast(Phases, FreeOf, 1 * GB);
		TestTrue(TEXT("unknown free space is not a block"), Forecast[0].bSufficient);
		TestTrue(TEXT("but the forecast says it was not checked"), !Forecast[0].Note.IsEmpty() && Forecast[0].FreeBytes < 0);
	}
	// The real move phases: on one volume nothing is copied; across volumes the destination volume needs the pack.
	{
		FMoveSizes Sizes;
		Sizes.SourceDir = TEXT("/same/Source");
		Sizes.DestinationDir = TEXT("/same/Destination");
		Sizes.BackupDir = TEXT("/same/Backups");
		Sizes.JobDir = TEXT("/same/Jobs");
		Sizes.SourceBytes = 8 * GB;
		Sizes.ReplacedBytes = 3 * GB;
		Sizes.LargestPackageBytes = 1 * GB;
		Sizes.LargestMapBytes = 2 * GB;
		Sizes.bBackup = true;
		Sizes.bReplace = true;
		TArray<FPhase> Phases = BuildMovePhases(Sizes);
		const bool bHasMove = Phases.ContainsByPredicate([](const FPhase& Phase) { return Phase.Name == TEXT("Move"); });
		// These paths do not exist, so all of them resolve to the same nearest folder, and therefore the same volume.
		TestFalse(TEXT("a same-volume move stages no copy"), bHasMove);
		TestTrue(TEXT("the backup phase covers the pack and what it replaces"), Phases[0].Name == TEXT("Backup") && Phases[0].Demands[0].PeakBytes == 11 * GB);
		Sizes.bBackupDone = true;
		Sizes.bClearDone = true;
		Sizes.bMoveDone = true;
		TestEqual(TEXT("finished steps leave only the resaves"), BuildMovePhases(Sizes).Num(), 2);
		Sizes.bResaveDone = true;
		TestEqual(TEXT("nothing is forecast for a job that has finished everything"), BuildMovePhases(Sizes).Num(), 0);
	}
	// Rollback: parking and staging.
	{
		FRollbackFolder Folder;
		Folder.LiveDir = TEXT("/same/Destination");
		Folder.LiveBytes = 5 * GB;
		Folder.BackupDir = TEXT("/same/Backup");
		Folder.BackupBytes = 7 * GB;
		const TArray<FPhase> Phases = BuildRollbackPhases({ Folder }, TEXT("/same/Jobs"));
		TestTrue(TEXT("the backup is staged beside the live folder"), Phases.Num() >= 1 && Phases.Last().Name == TEXT("Stage restore") && Phases.Last().Demands[0].PeakBytes == 7 * GB);
		TestEqual(TEXT("an empty live folder parks nothing"), BuildRollbackPhases({ FRollbackFolder() }, TEXT("/same/Jobs")).Num(), 0);
	}
	// The biggest package and map.
	{
		int64 Package = 0, Map = 0;
		FindLargest({ { TEXT("Maps/Level.umap"), 100 }, { TEXT("Maps/Level.uexp"), 50 }, { TEXT("Meshes/Rock.uasset"), 400 }, { TEXT("Meshes/Rock.ubulk"), 100 } },
			{ { TEXT("Maps/Level/A/B/Actor1.uasset"), 300 }, { TEXT("Other/Actor2.uasset"), 999 } }, {}, Package, Map);
		TestEqual(TEXT("the biggest package counts its sidecars"), Package, 500ll);
		TestEqual(TEXT("the biggest map counts its own actor files only"), Map, 450ll);
	}
	TestEqual(TEXT("the reserve converts gigabytes"), ReserveBytesFromGigabytes(10), 10 * GB);
	TestEqual(TEXT("a negative reserve is none"), ReserveBytesFromGigabytes(-3), 0ll);
	return true;
}

// Actor identity ------------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverActorIdentityTest, "AssetMover.Roadmap.ActorIdentity", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverActorIdentityTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover::ActorIdentity;
	FAssetMoverMapActorInventory Before = MakeInventory(true, true);
	AddActor(Before, TEXT("AAAA"), TEXT("/Game/__ExternalActors__/Src/1"));
	AddActor(Before, TEXT("BBBB"), TEXT("/Game/__ExternalActors__/Src/2"));
	AddActor(Before, TEXT("CCCC"), TEXT("/Game/__ExternalActors__/Src/3"));
	AddActor(Before, TEXT("DDDD"), TEXT("/Game/__ExternalActors__/Src/4"));

	// A clean move: same GUIDs under new packages, in another order, in another letter case.
	{
		FAssetMoverMapActorInventory After = MakeInventory(true, true);
		AddActor(After, TEXT("dddd"), TEXT("/Game/__ExternalActors__/Dst/4"));
		AddActor(After, TEXT("aaaa"), TEXT("/Game/__ExternalActors__/Dst/1"));
		AddActor(After, TEXT("BBBB"), TEXT("/Game/__ExternalActors__/Dst/2"));
		AddActor(After, TEXT("CCCC"), TEXT("/Game/__ExternalActors__/Dst/3"));
		const FAssetMoverActorIdentityResult Result = Diff(Before, After, TEXT("/Game/Dst/Map"));
		TestFalse(TEXT("the same actors under new package names are not a problem"), HasProblems(Result));
		TestTrue(TEXT("the baseline was complete"), Result.bBaselineComplete);
		TestEqual(TEXT("counts are kept"), Result.ActorsBefore + Result.ActorsAfter, 8);
	}
	// Everything that can go wrong, in one comparison.
	{
		FAssetMoverMapActorInventory After = MakeInventory(true, true);
		AddActor(After, TEXT("AAAA"), TEXT("/Game/__ExternalActors__/Dst/1"));
		AddActor(After, TEXT("AAAA"), TEXT("/Game/__ExternalActors__/Dst/1b"));
		AddActor(After, TEXT("BBBB"), TEXT("/Game/__ExternalActors__/Dst/2"), /*bVisible=*/false);
		AddActor(After, TEXT("CCCC"), TEXT("/Game/__ExternalActors__/Dst/3"), true, /*bLoadable=*/false);
		AddActor(After, TEXT("EEEE"), TEXT("/Game/__ExternalActors__/Dst/5"));
		const FAssetMoverActorIdentityResult Result = Diff(Before, After, TEXT("/Game/Dst/Map"));
		TestEqual(TEXT("DDDD is missing"), Result.MissingGuids.Num(), 1);
		TestEqual(TEXT("EEEE is unexpected"), Result.UnexpectedGuids.Num(), 1);
		TestEqual(TEXT("AAAA is duplicated"), Result.DuplicateGuids.Num(), 1);
		TestEqual(TEXT("BBBB is newly invisible"), Result.NewlyInvisible.Num(), 1);
		TestEqual(TEXT("CCCC no longer loads"), Result.NewlyUnloadable.Num(), 1);
		TestTrue(TEXT("it is a problem"), HasProblems(Result));
		TestTrue(TEXT("each kind has a line"), Describe(Result).Num() >= 5);
	}
	// An actor file the registry cannot see has no GUID: more of them than before is reported.
	{
		FAssetMoverMapActorInventory After = MakeInventory(true, true);
		for (const FAssetMoverActorIdentity& Actor : Before.Actors)
		{
			FAssetMoverActorIdentity& Copy = After.Actors.Add_GetRef(Actor);
			Copy.ActorPackage += TEXT("_moved");
		}
		FAssetMoverActorIdentity& Hidden = After.Actors.AddDefaulted_GetRef();
		Hidden.ActorPackage = TEXT("/Game/__ExternalActors__/Dst/hidden");
		Hidden.bVisible = false;
		const FAssetMoverActorIdentityResult Result = Diff(Before, After, TEXT("/Game/Dst/Map"));
		TestEqual(TEXT("one actor file is not visible to the map"), Result.NewlyInvisible.Num(), 1);
		TestEqual(TEXT("and no GUID is blamed for it"), Result.MissingGuids.Num() + Result.UnexpectedGuids.Num(), 0);
		// The same hidden file was there before the move: not new.
		FAssetMoverMapActorInventory WithHidden = Before;
		FAssetMoverActorIdentity& Old = WithHidden.Actors.AddDefaulted_GetRef();
		Old.ActorPackage = TEXT("/Game/__ExternalActors__/Src/hidden");
		Old.bVisible = false;
		TestEqual(TEXT("an actor file that was already hidden is not reported again"), Diff(WithHidden, After, TEXT("/Game/Dst/Map")).NewlyInvisible.Num(), 0);
	}
	// An incomplete baseline is stated, and does not invent unexpected actors.
	{
		FAssetMoverMapActorInventory Partial = MakeInventory(true, false);
		AddActor(Partial, TEXT("AAAA"), TEXT("/Game/__ExternalActors__/Src/1"));
		FAssetMoverMapActorInventory After = MakeInventory(true, true);
		AddActor(After, TEXT("AAAA"), TEXT("/Game/__ExternalActors__/Dst/1"));
		AddActor(After, TEXT("ZZZZ"), TEXT("/Game/__ExternalActors__/Dst/9"));
		const FAssetMoverActorIdentityResult Result = Diff(Partial, After, TEXT("/Game/Dst/Map"));
		TestFalse(TEXT("the baseline is marked incomplete"), Result.bBaselineComplete);
		TestEqual(TEXT("no actor is called unexpected without a complete baseline"), Result.UnexpectedGuids.Num(), 0);
		TestTrue(TEXT("but the incomplete baseline is a finding"), HasProblems(Result) && Describe(Result).Num() == 1);
	}
	// Not a World Partition map: nothing to compare, and nothing to report.
	{
		const FAssetMoverMapActorInventory NotApplicable = MakeInventory(false, true);
		FAssetMoverMapActorInventory After = MakeInventory(false, true);
		const FAssetMoverActorIdentityResult Result = Diff(NotApplicable, After, TEXT("/Game/Dst/Map"));
		TestFalse(TEXT("a plain map reports no actor identity problems"), Result.bBaselineComplete);
	}
	// Inventories are stored per map and phase.
	const FString First = GetInventoryPath(TEXT("/job"), TEXT("/Game/Dst/Map"), TEXT("before"));
	TestEqual(TEXT("paths are stable and case-insensitive on the map"), First, GetInventoryPath(TEXT("/job"), TEXT("/game/dst/MAP"), TEXT("before")));
	TestNotEqual(TEXT("before and after differ"), First, GetInventoryPath(TEXT("/job"), TEXT("/Game/Dst/Map"), TEXT("after")));
	return true;
}

// Selective actor retry ------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverRetrySelectionTest, "AssetMover.Roadmap.ActorRetrySelection", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverRetrySelectionTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover::Retry;
	TestEqual(TEXT("a selection file ignores blanks, comments and repeats"),
		ParseSelectionFile(TEXT("# header\n\n/Game/__ExternalActors__/A\r\n  /Game/__ExternalActors__/B  \n// note\n/Game/__ExternalActors__/A\n")),
		TArray<FString>({ TEXT("/Game/__ExternalActors__/A"), TEXT("/Game/__ExternalActors__/B") }));
	TestEqual(TEXT("a dependency is read from the loader message"), ExtractDependency({ TEXT("noise"), TEXT("Needs /Game/Vendor/BP_Door, which is not in the project.") }), FString(TEXT("/Game/Vendor/BP_Door")));
	TestTrue(TEXT("no message names no dependency"), ExtractDependency({ TEXT("noise") }).IsEmpty());
	TestEqual(TEXT("a map's own failure has its own category"), CategoryForResult(TEXT("skipped_errors"), true), FString(TEXT("map_load_failed")));
	TestEqual(TEXT("an actor's failure keeps the worker's result"), CategoryForResult(TEXT("save_failed"), false), FString(TEXT("save_failed")));
	TestEqual(TEXT("anything else is other"), CategoryForResult(TEXT("weird"), false), FString(TEXT("other")));

	const FString Map = TEXT("/Game/ThirdParty/Pack/Maps/Level");
	const FString Other = TEXT("/Game/ThirdParty/Pack/Maps/Second");
	const FString ActorRoot = AssetMover::GetExternalActorsPath(Map);
	FAssetMoverReport Report;
	Report.Job.Source = TEXT("/Game/Pack");
	Report.Job.Destination = TEXT("/Game/ThirdParty/Pack");
	Report.ActorFailures.Add(MakeFailure(Map, ActorRoot + TEXT("/0/1/ActorA"), TEXT("load_failed"), { TEXT("Needs /Game/Vendor/BP_Door, which is not in the project.") }, false));
	Report.ActorFailures.Add(MakeFailure(Map, ActorRoot + TEXT("/0/2/ActorB"), TEXT("save_failed"), {}, false));
	Report.ActorFailures.Add(MakeFailure(Other, AssetMover::GetExternalActorsPath(Other) + TEXT("/0/1/ActorC"), TEXT("load_failed"), {}, false));
	TestEqual(TEXT("the dependency is recorded"), Report.ActorFailures[0].Dependency, FString(TEXT("/Game/Vendor/BP_Door")));

	const TArray<FString> Maps = { Map, Other };
	auto Exists = [&ActorRoot](const FString& Package) { return Package == ActorRoot + TEXT("/0/3/OnDiskOnly"); };
	FAssetMoverActorRetrySelection Selection;
	FString Error;

	TestTrue(TEXT("no actors named: every recorded failure of the map"), ValidateSelection(Report, Map, {}, Maps, Exists, Selection, Error));
	TestEqual(TEXT("both of its failures, not the other map's"), Selection.ActorPackages.Num(), 2);
	TestTrue(TEXT("the source name of the map is accepted"), ValidateSelection(Report, TEXT("/Game/Pack/Maps/Level"), {}, Maps, Exists, Selection, Error) && Selection.MapPackage == Map);
	TestTrue(TEXT("a recorded actor is accepted"), ValidateSelection(Report, Map, { ActorRoot + TEXT("/0/2/ActorB") }, Maps, Exists, Selection, Error) && Selection.ActorPackages.Num() == 1);
	TestTrue(TEXT("an actor file that exists in this map's folder is accepted even if not recorded"), ValidateSelection(Report, Map, { ActorRoot + TEXT("/0/3/OnDiskOnly") }, Maps, Exists, Selection, Error));

	TestFalse(TEXT("another job's map is refused"), ValidateSelection(Report, TEXT("/Game/Elsewhere/Map"), {}, Maps, Exists, Selection, Error));
	TestTrue(TEXT("and the error says so"), Error.Contains(TEXT("not a map of this job")));
	TestFalse(TEXT("an actor of another map is refused"), ValidateSelection(Report, Map, { AssetMover::GetExternalActorsPath(Other) + TEXT("/0/1/ActorC") }, Maps, Exists, Selection, Error));
	TestTrue(TEXT("with nothing selected"), Selection.ActorPackages.IsEmpty());
	TestFalse(TEXT("an actor that is neither recorded nor on disk is refused"), ValidateSelection(Report, Map, { ActorRoot + TEXT("/9/9/Ghost") }, Maps, Exists, Selection, Error));
	TestFalse(TEXT("a path that climbs out is refused"), ValidateSelection(Report, Map, { ActorRoot + TEXT("/../../Game/Other") }, Maps, Exists, Selection, Error));
	TestFalse(TEXT("the actor root itself is not an actor"), ValidateSelection(Report, Map, { ActorRoot }, Maps, Exists, Selection, Error));
	TestFalse(TEXT("one bad entry refuses the whole request"), ValidateSelection(Report, Map, { ActorRoot + TEXT("/0/2/ActorB"), TEXT("/Game/Nope") }, Maps, Exists, Selection, Error));
	TestTrue(TEXT("and persists nothing"), Selection.ActorPackages.IsEmpty() && Selection.MapPackage.IsEmpty());
	FAssetMoverReport Clean;
	Clean.Job = Report.Job;
	TestFalse(TEXT("a map with no recorded failures has nothing to retry by default"), ValidateSelection(Clean, Map, {}, Maps, Exists, Selection, Error));

	// A map-level failure means every actor file of the map is retried.
	FAssetMoverReport WholeMap = Report;
	WholeMap.ActorFailures.Add(MakeFailure(Map, FString(), TEXT("skipped_errors"), {}, true));
	TestTrue(TEXT("a map-level failure selects the whole map"), ValidateSelection(WholeMap, Map, {}, Maps, Exists, Selection, Error) && Selection.ActorPackages.IsEmpty());

	// Unselected findings stay; selected ones are replaced by what is still failing.
	TArray<FAssetMoverActorFailure> Failures = Report.ActorFailures;
	MergeOutcome(Failures, Map, { ActorRoot + TEXT("/0/1/ActorA") }, {});
	TestEqual(TEXT("the retried actor leaves the list when it now works"), Failures.Num(), 2);
	TestTrue(TEXT("the unselected finding of the same map stays"), Failures.ContainsByPredicate([&](const FAssetMoverActorFailure& Failure) { return Failure.ActorPackage == ActorRoot + TEXT("/0/2/ActorB"); }));
	TestTrue(TEXT("another map's finding stays"), Failures.ContainsByPredicate([&](const FAssetMoverActorFailure& Failure) { return Failure.OwningMap == Other; }));
	TArray<FAssetMoverActorFailure> StillFailing = Report.ActorFailures;
	MergeOutcome(StillFailing, Map, { ActorRoot + TEXT("/0/1/ActorA") }, { MakeFailure(Map, ActorRoot + TEXT("/0/1/ActorA"), TEXT("load_failed"), {}, false) });
	TestEqual(TEXT("an actor that still fails is recorded once"), StillFailing.Num(), 3);
	TArray<FAssetMoverActorFailure> WholeRetry = Report.ActorFailures;
	MergeOutcome(WholeRetry, Map, {}, {});
	TestEqual(TEXT("retrying the whole map clears only that map"), WholeRetry.Num(), 1);
	return true;
}

// Worker diagnostics --------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverWorkerDiagnosticsTest, "AssetMover.Roadmap.WorkerDiagnostics", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverWorkerDiagnosticsTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover::Diagnostics;
	TestEqual(TEXT("recent package progress"), ClassifyActivity(2.0, 1.0), FString(TEXT("package_progress")));
	TestEqual(TEXT("only the log"), ClassifyActivity(RecentSeconds + 1.0, 3.0), FString(TEXT("log_only")));
	TestEqual(TEXT("neither"), ClassifyActivity(RecentSeconds + 1.0, RecentSeconds + 1.0), FString(TEXT("idle")));

	FAssetMoverProgress Progress;
	Progress.JobId = TEXT("job1");
	Progress.Workers.Add(Make(TEXT("verify-map-Castle"), 4242, 125.5, 3.0, 1.5, 1800.0, 7200.0, TEXT("/jobs/job1/logs/verify-map-Castle.log")));
	Progress.Workers.Add(Make(TEXT("verify-map-Keep"), 4243, 90.0, 200.0, 2.0, 1800.0, 7200.0, TEXT("/jobs/job1/logs/verify-map-Keep.log")));
	FString Json;
	TestTrue(TEXT("progress serializes"), FJsonObjectConverter::UStructToJsonObjectString(Progress, Json));

	TSharedPtr<FJsonObject> Object;
	TestTrue(TEXT("and parses as JSON"), FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Object) && Object.IsValid());
	const TArray<TSharedPtr<FJsonValue>>* Workers = nullptr;
	TestTrue(TEXT("with a workers array"), Object->TryGetArrayField(TEXT("workers"), Workers) && Workers->Num() == 2);
	if (Workers && Workers->Num() == 2)
	{
		const TSharedPtr<FJsonObject> First = (*Workers)[0]->AsObject();
		for (const TCHAR* Key : { TEXT("worker"), TEXT("processId"), TEXT("elapsedSeconds"), TEXT("secondsSincePackageProgress"), TEXT("secondsSinceLogGrowth"),
			TEXT("activity"), TEXT("idleLimitSeconds"), TEXT("logOnlyLimitSeconds"), TEXT("logPath") })
		{
			TestTrue(FString::Printf(TEXT("workers[0] has %s"), Key), First->HasField(Key));
		}
		TestEqual(TEXT("the first worker is advancing"), First->GetStringField(TEXT("activity")), FString(TEXT("package_progress")));
		TestEqual(TEXT("the second is log only"), (*Workers)[1]->AsObject()->GetStringField(TEXT("activity")), FString(TEXT("log_only")));
		TestEqual(TEXT("limits are carried through"), First->GetNumberField(TEXT("logOnlyLimitSeconds")), 7200.0);
	}

	FAssetMoverProgress RoundTrip;
	TestTrue(TEXT("it reads back"), FJsonObjectConverter::JsonObjectStringToUStruct(Json, &RoundTrip));
	TestEqual(TEXT("both workers survive"), RoundTrip.Workers.Num(), 2);
	TestEqual(TEXT("with their logs"), RoundTrip.Workers[1].LogPath, FString(TEXT("/jobs/job1/logs/verify-map-Keep.log")));

	// A progress.json written before this field existed still reads, with no workers.
	FAssetMoverProgress Old;
	TestTrue(TEXT("an older file reads"), FJsonObjectConverter::JsonObjectStringToUStruct(TEXT("{\"jobId\":\"old\",\"stage\":\"Move\",\"done\":1,\"total\":3}"), &Old));
	TestTrue(TEXT("with no workers"), Old.Workers.IsEmpty() && Old.JobId == TEXT("old"));
	TestTrue(TEXT("the text names the worker and its activity"), Describe(Progress.Workers[0]).Contains(TEXT("verify-map-Castle")) && Describe(Progress.Workers[0]).Contains(TEXT("advancing")));
	return true;
}

// Write access --------------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverWriteAccessTest, "AssetMover.Roadmap.WriteAccess", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverWriteAccessTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover::WriteAccess;
	FFileFacts Plain;
	Plain.bExists = true;
	TestTrue(TEXT("a plain file is writable"), Classify(Plain, false) == EState::Writable);
	FFileFacts ReadOnly = Plain;
	ReadOnly.bReadOnlyOnDisk = true;
	TestTrue(TEXT("a read-only file is read-only"), Classify(ReadOnly, false) == EState::ReadOnly);
	FFileFacts Locked = ReadOnly;
	Locked.bProviderAnswered = true;
	Locked.bCheckedOutByOther = true;
	TestTrue(TEXT("checked out by someone else wins over read-only"), Classify(Locked, true) == EState::LockedElsewhere);
	TestTrue(TEXT("with a provider required, no answer is unknown"), Classify(Plain, true) == EState::Unknown);
	FFileFacts Answered = Plain;
	Answered.bProviderAnswered = true;
	TestTrue(TEXT("an answered, plain file is writable"), Classify(Answered, true) == EState::Writable);
	Answered.bProviderUnknown = true;
	TestTrue(TEXT("a provider that says unknown is unknown"), Classify(Answered, true) == EState::Unknown);

	auto Finding = [](const TCHAR* Path, EChange Kind, EState State, const TCHAR* Who = TEXT(""))
	{
		FFinding Result;
		Result.Path = Path;
		Result.Kind = Kind;
		Result.State = State;
		Result.Detail = Who;
		return Result;
	};
	const TArray<FFinding> Findings = { Finding(TEXT("/c/DefaultEngine.ini"), EChange::ConfigEdit, EState::ReadOnly), Finding(TEXT("/c/A.uasset"), EChange::Move, EState::ReadOnly),
		Finding(TEXT("/c/B.uasset"), EChange::Resave, EState::LockedElsewhere, TEXT("alice")), Finding(TEXT("/c/C.uasset"), EChange::Move, EState::Unknown), Finding(TEXT("/c/D.uasset"), EChange::Add, EState::Writable) };
	const FGroups Groups = Group(Findings);
	TestEqual(TEXT("read-only"), Groups.ReadOnly.Num(), 2);
	TestEqual(TEXT("locked"), Groups.LockedElsewhere.Num(), 1);
	TestEqual(TEXT("unknown"), Groups.Unknown.Num(), 1);
	TestEqual(TEXT("writable"), Groups.Writable, 1);

	const FDecision Quiet = Decide(Groups, EAssetMoverSourceControlMode::Off, false, false);
	TestEqual(TEXT("without -CheckWriteAccess or source control nothing blocks"), Quiet.Blockers.Num(), 0);
	const FDecision Gate = Decide(Groups, EAssetMoverSourceControlMode::Off, true, false);
	TestEqual(TEXT("-CheckWriteAccess blocks on the read-only file that will be edited"), Gate.Blockers.Num(), 1);
	TestTrue(TEXT("a read-only file that is only moved is a warning"), Gate.Warnings.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("A.uasset")); }));
	const FDecision Check = Decide(Groups, EAssetMoverSourceControlMode::Check, false, true);
	TestEqual(TEXT("Check reports locked and unknown files as warnings"), Check.Blockers.Num(), 0);
	TestTrue(TEXT("naming who has it"), Check.Warnings.ContainsByPredicate([](const FString& Line) { return Line.Contains(TEXT("alice")); }));
	const FDecision Require = Decide(Groups, EAssetMoverSourceControlMode::Require, false, true);
	TestEqual(TEXT("Require blocks every group"), Require.Blockers.Num(), 4);
	TestTrue(TEXT("a missing provider blocks under Require"), !Decide(FGroups(), EAssetMoverSourceControlMode::Require, false, false).Blockers.IsEmpty());
	TestTrue(TEXT("and warns under Check"), Decide(FGroups(), EAssetMoverSourceControlMode::Check, false, false).Warnings.Num() == 1);

	const FAssetMoverWriteAccessSummary Summary = Summarize(Groups, EAssetMoverSourceControlMode::Check, TEXT("Perforce"), 1);
	TestTrue(TEXT("the summary keeps counts and provider"), Summary.bChecked && Summary.Provider == TEXT("Perforce") && Summary.Writable == 1);
	TestEqual(TEXT("lists are cut"), Summary.ReadOnly.Num(), 1);
	TestFalse(TEXT("and say they were cut"), Summary.Notes.IsEmpty());

	EAssetMoverSourceControlMode Mode = EAssetMoverSourceControlMode::Off;
	TestTrue(TEXT("modes parse"), TryParseMode(TEXT("require"), Mode) && Mode == EAssetMoverSourceControlMode::Require);
	TestFalse(TEXT("unknown modes are refused"), TryParseMode(TEXT("auto"), Mode));

	// The change set: a moved package is also resaved at its destination; a plain file is not.
	const TArray<FPlannedChange> Changes = BuildChangeSet({ { TEXT("/s/A.uasset"), TEXT("/d/A.uasset") }, { TEXT("/s/Notes.txt"), TEXT("/d/Notes.txt") } }, { TEXT("/d/Old.uasset") }, { TEXT("/c/DefaultEngine.ini") });
	auto Count = [&Changes](EChange Kind) { return Changes.FilterByPredicate([Kind](const FPlannedChange& Change) { return Change.Kind == Kind; }).Num(); };
	TestEqual(TEXT("two moves"), Count(EChange::Move), 2);
	TestEqual(TEXT("two adds"), Count(EChange::Add), 2);
	TestEqual(TEXT("one resave, for the package"), Count(EChange::Resave), 1);
	TestEqual(TEXT("one removal"), Count(EChange::Remove), 1);
	TestEqual(TEXT("one config edit"), Count(EChange::ConfigEdit), 1);

	// Inspecting real files reads attributes only: it creates nothing and changes no byte, and finds the read-only file.
	const FString Root = MakeRoadmapTestFolder(TEXT("WriteAccess"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*Root, false, true);
	};
	const FString Writable = Root / TEXT("Writable.uasset");
	const FString Locked2 = Root / TEXT("ReadOnly.uasset");
	FFileHelper::SaveStringToFile(TEXT("w"), *Writable);
	FFileHelper::SaveStringToFile(TEXT("r"), *Locked2);
	FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*Locked2, true);
	ON_SCOPE_EXIT
	{
		FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*Locked2, false);
	};
	TArray<FString> Before;
	IFileManager::Get().FindFilesRecursive(Before, *Root, TEXT("*"), true, true);
	TArray<FFinding> Inspected;
	bool bProvider = true;
	FString Provider;
	Inspect({ { Writable, EChange::Resave }, { Locked2, EChange::Resave }, { Root / TEXT("New.uasset"), EChange::Add } }, EAssetMoverSourceControlMode::Off, Inspected, bProvider, Provider);
	TArray<FString> After;
	IFileManager::Get().FindFilesRecursive(After, *Root, TEXT("*"), true, true);
	TestEqual(TEXT("inspecting leaves the folder exactly as it was (no probe files)"), After.Num(), Before.Num());
	const FGroups Real = Group(Inspected);
	TestEqual(TEXT("the read-only file is found"), Real.ReadOnly.Num(), 1);
	TestEqual(TEXT("the other two are writable"), Real.Writable, 2);
	TestFalse(TEXT("source control off means no provider is used"), bProvider);
	return true;
}

// Rollback preview ----------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverRollbackPreviewTest, "AssetMover.Roadmap.RollbackPreviewReadOnly", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverRollbackPreviewTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	const FString Jobs = GetJobsDirectory();
	TestTrue(TEXT("a preview folder beside the jobs is separate"), IsPreviewOutputSeparate(Jobs / TEXT("../RollbackPreviews/x"), Jobs));
	TestFalse(TEXT("a preview inside a job folder is not"), IsPreviewOutputSeparate(Jobs / TEXT("someJob/preview"), Jobs));
	TestFalse(TEXT("the jobs folder itself is not"), IsPreviewOutputSeparate(Jobs, Jobs));

	// A job whose backup is gone: the preview says why a rollback would be refused, and writes nothing to the job.
	const FString JobId = TEXT("preview-test-") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12);
	const FString JobDir = GetJobDirectory(JobId);
	const FString PreviewDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/RollbackPreviews")) / JobId;
	ON_SCOPE_EXIT
	{
		IFileManager::Get().DeleteDirectory(*JobDir, false, true);
		IFileManager::Get().DeleteDirectory(*PreviewDir, false, true);
	};
	FAssetMoverReport Report;
	Report.Job.JobId = JobId;
	Report.Job.Source = TEXT("/Game/AssetMoverPreviewTestSource");
	Report.Job.Destination = TEXT("/Game/AssetMoverPreviewTestTarget");
	Report.Job.bBackup = true;
	Report.Status = TEXT("succeeded");
	FAssetMoverStage& Move = Report.Stages.AddDefaulted_GetRef();
	Move.Name = TEXT("Move");
	Move.Status = TEXT("done");
	TestTrue(TEXT("the test job is written"), SaveJson(Report, JobDir / TEXT("report.json")));
	const FString ReportPath = JobDir / TEXT("report.json");
	const FString ReportHash = HashFileText(ReportPath);
	TArray<FString> FilesBefore;
	IFileManager::Get().FindFilesRecursive(FilesBefore, *JobDir, TEXT("*"), true, true);

	FAssetMoverRunOptions Options;
	FAssetMoverRollbackPreview Preview;
	TestEqual(TEXT("the preview is produced"), RunRollbackPreview(JobId, Options, &Preview), 0);
	TestFalse(TEXT("a job without a backup would be refused"), Preview.bWouldProceed);
	TestTrue(TEXT("and the reason is the backup"), Preview.Blocker.Contains(TEXT("backup")));
	TestEqual(TEXT("it names the job"), Preview.JobId, JobId);
	TestEqual(TEXT("the job's report is byte for byte the same"), HashFileText(ReportPath), ReportHash);
	TArray<FString> FilesAfter;
	IFileManager::Get().FindFilesRecursive(FilesAfter, *JobDir, TEXT("*"), true, true);
	TestEqual(TEXT("nothing was added to the job folder"), FilesAfter.Num(), FilesBefore.Num());
	TestFalse(TEXT("no rollback marker"), FPaths::DirectoryExists(JobDir / TEXT("rollback")));
	TestFalse(TEXT("no rollback-before copy of the report"), FPaths::FileExists(JobDir / TEXT("rollback-before.json")));
	TestTrue(TEXT("the preview is stored apart from the job"), FPaths::FileExists(PreviewDir / TEXT("preview.json")) && FPaths::FileExists(PreviewDir / TEXT("preview.md")));

	AddExpectedError(TEXT("There is no readable report for job no-such-job-xyz"), EAutomationExpectedErrorFlags::Contains, 1);
	TestEqual(TEXT("an unknown job cannot be previewed"), RunRollbackPreview(TEXT("no-such-job-xyz"), Options, nullptr), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverRoadmapReviewFixesTest, "AssetMover.Roadmap.ReviewFixes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAssetMoverRoadmapReviewFixesTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;

	// Fix 2: a crash while rehome loads its map must not mark the map as crashed (that skips its actors, map resave and verify).
	TestFalse(TEXT("rehome map load crash is not recorded"), Retry::ShouldRecordCrash(TEXT("rehome"), TEXT("/Game/Dest/Maps/Demo"), TEXT("/Game/Dest/Maps/Demo")));
	TestFalse(TEXT("rehome map match ignores case"), Retry::ShouldRecordCrash(TEXT("rehome"), TEXT("/game/dest/maps/demo"), TEXT("/Game/Dest/Maps/Demo")));
	TestTrue(TEXT("rehome actor file crash is still recorded"), Retry::ShouldRecordCrash(TEXT("rehome"), TEXT("/Game/Dest/__ExternalActors__/Maps/Demo/A/B/C"), TEXT("/Game/Dest/Maps/Demo")));
	TestTrue(TEXT("resave first package crash is still recorded"), Retry::ShouldRecordCrash(TEXT("resave"), TEXT("/Game/Dest/SM_Rock"), TEXT("/Game/Dest/SM_Rock")));
	TestTrue(TEXT("verify first package crash is still recorded"), Retry::ShouldRecordCrash(TEXT("verify"), TEXT("/Game/Dest/Maps/Demo"), TEXT("/Game/Dest/Maps/Demo")));
	TestFalse(TEXT("empty package name is ignored"), Retry::ShouldRecordCrash(TEXT("resave"), FString(), TEXT("/Game/Dest/SM_Rock")));

	// Fix 3: saved job options survive Resume (including -LocalChanges=Block) unless explicitly overridden on the command line.
	FAssetMoverRunOptions Initial;
	Initial.LocalChanges = EAssetMoverLocalChangesPolicy::Block;
	Initial.Portability = EAssetMoverPortabilityTarget::Both;
	Initial.PathLengthBudget = 180;
	Initial.bStrictPathLength = true;
	Initial.bCheckWriteAccess = true;
	Initial.SourceControl = EAssetMoverSourceControlMode::Require;
	Initial.MinimumFreeSpaceGB = 25;
	Initial.bVerifyActorIdentity = true;

	FAssetMoverJob SavedJob;
	SaveOptionsToJob(Initial, SavedJob);
	TestTrue(TEXT("job records that options were saved"), SavedJob.bHasSavedOptions);

	FAssetMoverRunOptions Resumed;
	ApplySavedOptionsFromJob(SavedJob, Resumed);
	TestTrue(TEXT("resume keeps LocalChanges=Block"), Resumed.LocalChanges == EAssetMoverLocalChangesPolicy::Block);
	TestTrue(TEXT("resume keeps Portability=Both"), Resumed.Portability == EAssetMoverPortabilityTarget::Both);
	TestEqual(TEXT("resume keeps PathLengthBudget"), Resumed.PathLengthBudget, 180);
	TestTrue(TEXT("resume keeps StrictPathLength"), Resumed.bStrictPathLength);
	TestTrue(TEXT("resume keeps CheckWriteAccess"), Resumed.bCheckWriteAccess);
	TestTrue(TEXT("resume keeps SourceControl=Require"), Resumed.SourceControl == EAssetMoverSourceControlMode::Require);
	TestEqual(TEXT("resume keeps MinimumFreeSpaceGB"), Resumed.MinimumFreeSpaceGB, 25);
	TestTrue(TEXT("resume keeps VerifyActorIdentity"), Resumed.bVerifyActorIdentity);

	FAssetMoverRunOptions Overridden;
	Overridden.LocalChanges = EAssetMoverLocalChangesPolicy::Allow;
	Overridden.bLocalChangesSet = true;
	Overridden.MinimumFreeSpaceGB = 0;
	Overridden.bMinimumFreeSpaceGBSet = true;
	ApplySavedOptionsFromJob(SavedJob, Overridden);
	TestTrue(TEXT("explicit -LocalChanges=Allow overrides saved Block"), Overridden.LocalChanges == EAssetMoverLocalChangesPolicy::Allow);
	TestEqual(TEXT("explicit -MinFreeSpaceGB=0 overrides saved 25"), Overridden.MinimumFreeSpaceGB, 0);
	TestTrue(TEXT("unset switches still restore from job"), Overridden.bVerifyActorIdentity && Overridden.SourceControl == EAssetMoverSourceControlMode::Require);

	FAssetMoverJob LegacyJob;
	FAssetMoverRunOptions LegacyResume;
	LegacyResume.LocalChanges = EAssetMoverLocalChangesPolicy::Warn;
	ApplySavedOptionsFromJob(LegacyJob, LegacyResume);
	TestTrue(TEXT("legacy job without saved options leaves defaults alone"), LegacyResume.LocalChanges == EAssetMoverLocalChangesPolicy::Warn);

	// Fix 5: retries and rollbacks never overwrite the destination baseline on Finish.
	TestTrue(TEXT("initial move finish records baseline"), Baseline::ShouldRecordOnFinish(false, false));
	TestFalse(TEXT("retry finish does not overwrite baseline"), Baseline::ShouldRecordOnFinish(true, false));
	TestFalse(TEXT("rollback finish does not record baseline"), Baseline::ShouldRecordOnFinish(false, true));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
