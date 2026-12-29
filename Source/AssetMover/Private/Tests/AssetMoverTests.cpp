#include "AssetMoverBatch.h"
#include "AssetMoverCommandlet.h"
#include "AssetMoverCore.h"
#include "AssetMoverIntegrity.h"
#include "AssetMoverPipeline.h"
#include "AssetMoverSettings.h"
#include "AssetMoverText.h"
#include "AssetMoverWorker.h"
#include "Engine/Level.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"

#if PLATFORM_UNIX || PLATFORM_MAC
#include <sys/stat.h>
#include <unistd.h>
#endif

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	/**
	 * Puts the project's DefaultEngine.ini back as it was when the scope began. Tests that run the Redirect stage write real
	 * redirects for their scratch folders there, and those must not outlive the test.
	 */
	struct FScopedDefaultEngineIni
	{
		FString Path = AssetMover::GetDefaultEngineIniPath();
		TArray<uint8> Bytes;
		bool bExisted = FFileHelper::LoadFileToArray(Bytes, *Path, FILEREAD_Silent);

		~FScopedDefaultEngineIni()
		{
			if (bExisted)
			{
				FFileHelper::SaveArrayToFile(Bytes, *Path);
			}
			else
			{
				IFileManager::Get().Delete(*Path, false, true, true);
			}
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverValidateMoveTest,
	"AssetMover.Paths.ValidateMove",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverValidateMoveTest::RunTest(const FString& Parameters)
{
	FString Error;
	TestTrue(TEXT("pack to ThirdParty"), AssetMover::ValidateMove(TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/StylArts_Castle"), Error));
	TestTrue(TEXT("trailing slashes are ignored"), AssetMover::ValidateMove(TEXT("/Game/Castle/"), TEXT("Game/ThirdParty/Castle/"), Error));
	TestFalse(TEXT("same folder"), AssetMover::ValidateMove(TEXT("/Game/Castle"), TEXT("/Game/castle"), Error));
	TestFalse(TEXT("destination inside source"), AssetMover::ValidateMove(TEXT("/Game/Castle"), TEXT("/Game/Castle/Moved"), Error));
	TestFalse(TEXT("source inside destination"), AssetMover::ValidateMove(TEXT("/Game/ThirdParty/Castle"), TEXT("/Game/ThirdParty"), Error));
	TestFalse(TEXT("content root"), AssetMover::ValidateMove(TEXT("/Game"), TEXT("/Game/ThirdParty/All"), Error));
	TestFalse(TEXT("engine content is read-only"), AssetMover::ValidateMove(TEXT("/Engine/BasicShapes"), TEXT("/Game/ThirdParty/BasicShapes"), Error));
	TestFalse(TEXT("engine content stays put within its root too"), AssetMover::ValidateMove(TEXT("/Engine/BasicShapes"), TEXT("/Engine/MovedShapes"), Error));
	TestFalse(TEXT("actor file folder"), AssetMover::ValidateMove(TEXT("/Game/__ExternalActors__/Castle"), TEXT("/Game/ThirdParty/Castle"), Error));
	TestTrue(TEXT("prefix that is not a folder boundary"), AssetMover::ValidateMove(TEXT("/Game/Castle"), TEXT("/Game/CastleofEternalMist"), Error));
	return true;
}

#if PLATFORM_UNIX || PLATFORM_MAC
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverNestedLinkTest, "AssetMover.Safety.NestedLink",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverNestedLinkTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	FAssetMoverJob Job;
	Job.JobId = MakeJobId();
	Job.Source = TEXT("/Game/_AMLink") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	Job.Destination = Job.Source + TEXT("Moved");
	Job.bDryRun = true;
	FString Pack;
	if (!TestTrue(TEXT("mapped pack"), ContentPathToDirectory(Job.Source, Pack)))
	{
		return false;
	}
	const FString JobDir = GetJobDirectory(Job.JobId);
	const FString Target = FPaths::ConvertRelativePathToFull(JobDir / TEXT("outside"));
	const FString Link = Pack / TEXT("Nested/LinkedFolder");
	const FString Copy = JobDir / TEXT("copy");
	IFileManager& Files = IFileManager::Get();
	ON_SCOPE_EXIT
	{
		unlink(TCHAR_TO_UTF8(*Link));
		Files.DeleteDirectory(*Pack, false, true);
		Files.DeleteDirectory(*JobDir, false, true);
	};
	Files.MakeDirectory(*FPaths::GetPath(Link), true);
	Files.MakeDirectory(*Target, true);
	TestTrue(TEXT("wrote outside file"), FFileHelper::SaveStringToFile(TEXT("foreign"), *(Target / TEXT("outside.txt"))));
	if (!TestEqual(TEXT("created link inside pack"), symlink(TCHAR_TO_UTF8(*Target), TCHAR_TO_UTF8(*Link)), 0))
	{
		return false;
	}

	FAssetMoverRunOptions Options;
	Options.bIgnoreRunningEditors = true;
	FAssetMoverPipeline Pipeline(Job, Options);
	AddExpectedError(TEXT("Cannot safely read .*LinkedFolder"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 1);
	TestEqual(TEXT("preflight refused pack"), Pipeline.Run(), 1);
	TestTrue(TEXT("preflight named the nested link"), FString::Join(Pipeline.GetReport().Errors, TEXT(" ")).Contains(Link));
	TestEqual(TEXT("size check excludes outside file"), GetDirStats(Pack).Files, 0);
	FString Error;
	TestFalse(TEXT("backup refuses linked subtree"), CopyDirectory(Pack, Copy, Error));
	TestTrue(TEXT("copy error names link"), Error.Contains(Link));
	TestFalse(TEXT("no partial backup created"), Files.DirectoryExists(*Copy));

	// A cycle must also stop at the link itself, without descending into it.
	const FString Loop = Target / TEXT("Loop");
	if (TestEqual(TEXT("created cycle"), symlink(TCHAR_TO_UTF8(*Target), TCHAR_TO_UTF8(*Loop)), 0))
	{
		ON_SCOPE_EXIT { unlink(TCHAR_TO_UTF8(*Loop)); };
		TArray<FString> Listed;
		TestFalse(TEXT("cycle refused"), ListFilesWithoutLinks(Target, Listed, &Error));
		TestTrue(TEXT("cycle error names link"), Error.Contains(Loop));
	}
	return true;
}
#endif

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverChildTimeoutTest, "AssetMover.Safety.ChildTimeout",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverChildTimeoutTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	FAssetMoverJob Job;
	Job.JobId = MakeJobId();
	FAssetMoverPipeline Pipeline(Job, FAssetMoverRunOptions());
	Pipeline.JobDir = GetJobDirectory(Job.JobId);
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Pipeline.JobDir, false, true); };

	// This process will exit on its own even if the timeout is broken.
	uint32 ChildId = 0;
#if PLATFORM_WINDOWS
	const TCHAR* Exe = TEXT("C:\\Windows\\System32\\PING.EXE");
	const TCHAR* Args = TEXT("-n 4 127.0.0.1");
#else
	const TCHAR* Exe = TEXT("/bin/sleep");
	const TCHAR* Args = TEXT("3");
#endif
	FProcHandle Child = FPlatformProcess::CreateProc(Exe, Args, !PLATFORM_WINDOWS, true, true, &ChildId, 0, nullptr, nullptr);
	if (!TestTrue(TEXT("started idle child"), Child.IsValid()))
	{
		return false;
	}
	TestTrue(TEXT("recorded idle child"), RecordActiveChild(Pipeline.JobDir, ChildId, FPaths::GetCleanFilename(Exe), TEXT("idle")));
	int32 ExitCode = 0;
	FString TimeoutReason;
	AddExpectedError(TEXT("no package progress"), EAutomationExpectedErrorFlags::Contains, 1);
	const auto Result = Pipeline.WaitForChild(Child, ChildId, TEXT("idle"), Pipeline.JobDir / TEXT("idle.log"),
		Pipeline.JobDir / TEXT("idle.progress"), 0.25, ExitCode, TimeoutReason);
	TestTrue(TEXT("idle child timed out"), Result == FAssetMoverPipeline::EChildResult::TimedOut);
	TestTrue(TEXT("idle diagnostic includes the log and override"), TimeoutReason.Contains(TEXT("idle.log")) && TimeoutReason.Contains(TEXT("-WorkerStallMinutes")));
	TestTrue(TEXT("timeout never returns success"), ExitCode != 0);
	TestTrue(TEXT("child no longer running"), GetProcessState(ChildId) == EProcessState::Gone);
	TestFalse(TEXT("cleared child marker"), FPaths::FileExists(Pipeline.JobDir / TEXT("active-children") / FString::Printf(TEXT("%u.pid"), ChildId)));

	// Drive progress from the observer while the child outlives several stall intervals.
	struct FProgressWriter : IAssetMoverRunObserver
	{
		FString Path;
		virtual void Tick() override
		{
			FFileHelper::SaveStringToFile(TEXT("START /Game/Example\n"), *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
				&IFileManager::Get(), FILEWRITE_Append);
		}
	} Writer;
	Writer.Path = Pipeline.JobDir / TEXT("active.progress");
	FProcHandle Active = FPlatformProcess::CreateProc(Exe, Args, !PLATFORM_WINDOWS, true, true, &ChildId, 0, nullptr, nullptr);
	if (!TestTrue(TEXT("started active child"), Active.IsValid()))
	{
		return false;
	}
	Pipeline.Observer = &Writer;
	const auto ActiveResult = Pipeline.WaitForChild(Active, ChildId, TEXT("active"), Pipeline.JobDir / TEXT("active.log"),
		Writer.Path, 0.5, ExitCode, TimeoutReason);
	Pipeline.Observer = nullptr;
	TestTrue(TEXT("progress resets the stall limit"), ActiveResult == FAssetMoverPipeline::EChildResult::Completed);
	TestEqual(TEXT("kept natural exit code"), ExitCode, 0);

	// ResavePackages has no progress file. Long loads can also run between START and DONE.
	Writer.Path = Pipeline.JobDir / TEXT("map.log");
	FProcHandle Map = FPlatformProcess::CreateProc(Exe, Args, !PLATFORM_WINDOWS, true, true, &ChildId, 0, nullptr, nullptr);
	if (!TestTrue(TEXT("started map child"), Map.IsValid()))
	{
		return false;
	}
	Pipeline.Observer = &Writer;
	const auto MapResult = Pipeline.WaitForChild(Map, ChildId, TEXT("map"), Writer.Path, FString(), 1.25, ExitCode, TimeoutReason);
	Pipeline.Observer = nullptr;
	TestTrue(TEXT("log growth keeps a map resave alive"), MapResult == FAssetMoverPipeline::EChildResult::Completed);
	TestEqual(TEXT("map exited naturally"), ExitCode, 0);

	// A stuck worker can repeat a warning forever after START.
	Writer.Path = Pipeline.JobDir / TEXT("noisy.log");
	const FString StuckPath = Pipeline.JobDir / TEXT("noisy.progress");
	TestTrue(TEXT("wrote initial start"), FFileHelper::SaveStringToFile(TEXT("START /Game/Example\n"), *StuckPath));
	FProcHandle Noisy = FPlatformProcess::CreateProc(Exe, Args, !PLATFORM_WINDOWS, true, true, &ChildId, 0, nullptr, nullptr);
	if (!TestTrue(TEXT("started noisy child"), Noisy.IsValid()))
	{
		return false;
	}
	AddExpectedError(TEXT("log activity alone"), EAutomationExpectedErrorFlags::Contains, 1);
	Pipeline.Observer = &Writer;
	const auto NoisyResult = Pipeline.WaitForChild(Noisy, ChildId, TEXT("noisy"), Writer.Path, StuckPath, 0.3, ExitCode, TimeoutReason);
	Pipeline.Observer = nullptr;
	TestTrue(TEXT("log alone cannot extend one package forever"), NoisyResult == FAssetMoverPipeline::EChildResult::TimedOut);
	TestTrue(TEXT("reports the extension limit"), TimeoutReason.Contains(TEXT("log activity alone")) && TimeoutReason.Contains(TEXT("noisy.log")));
	TestTrue(TEXT("noisy timeout never succeeds"), ExitCode != 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverRehomeProgressTest, "AssetMover.Safety.RehomeProgress",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverRehomeProgressTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	// A map alone exercises the initial load without saving any actor packages.
	const FString Dir = GetJobDirectory(MakeJobId());
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Dir, false, true); };
	const FString List = Dir / TEXT("list.txt");
	const FString Progress = Dir / TEXT("rehome.progress");
	TestTrue(TEXT("wrote map list"), FFileHelper::SaveStringToFile(TEXT("/Engine/Maps/Entry\n"), *List));
	TestEqual(TEXT("loaded map"), RunWorker(TEXT("rehome"), List, Dir / TEXT("report.json"), Progress,
		TEXT("/Game/Example"), Dir / TEXT("snapshot")), 0);
	TArray<FString> Lines;
	TestTrue(TEXT("read progress"), FFileHelper::LoadFileToStringArray(Lines, *Progress));
	TestTrue(TEXT("map load recorded before the actor loop"), Lines == TArray<FString>({ TEXT("START /Engine/Maps/Entry"), TEXT("DONE /Engine/Maps/Entry") }));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverCommandletGuardTest, "AssetMover.Safety.CommandletGuards",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverCommandletGuardTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	UAssetMoverCommandlet* Commandlet = NewObject<UAssetMoverCommandlet>();
	AddExpectedError(TEXT("WorkerStallMinutes must be"), EAutomationExpectedErrorFlags::Contains, 8);
	for (const TCHAR* Invalid : { TEXT(""), TEXT("="), TEXT("=0"), TEXT("=60s"), TEXT("=-1"), TEXT("=1.5"), TEXT("=1441"), TEXT("=4294967297") })
	{
		TestEqual(TEXT("invalid timeout rejected"), Commandlet->Main(FString(TEXT("-ScanOrphans -WorkerStallMinutes")) + Invalid), 1);
	}
	TestEqual(TEXT("minimum timeout"), Commandlet->Main(TEXT("-ScanOrphans -WorkerStallMinutes=1")), 0);
	TestEqual(TEXT("maximum timeout"), Commandlet->Main(TEXT("-ScanOrphans -WorkerStallMinutes=1440")), 0);
	AddExpectedError(TEXT("Cannot quarantine files"), EAutomationExpectedErrorFlags::Contains, 2);
	TestEqual(TEXT("preview cannot quarantine"), Commandlet->Main(TEXT("-Preview -ScanOrphans -Quarantine")), 1);
	TestEqual(TEXT("dry run cannot quarantine"), Commandlet->Main(TEXT("-DryRun -ScanOrphans -Quarantine")), 1);
	AddExpectedError(TEXT("Worker runs cannot be combined"), EAutomationExpectedErrorFlags::Contains, 2);
	TestEqual(TEXT("preview cannot resave"), Commandlet->Main(TEXT("-Worker=resave -Preview")), 1);
	TestEqual(TEXT("dry run cannot resave"), Commandlet->Main(TEXT("-Worker=resave -DryRun")), 1);

	const FString Id = MakeJobId();
	const FString JobDir = GetJobDirectory(Id);
	const FString JobPath = JobDir / TEXT("job.json");
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*JobDir, false, true); };
	FAssetMoverJob Job;
	Job.JobId = Id + TEXT("/other");
	TestTrue(TEXT("wrote job with invalid ID"), SaveJson(Job, JobPath));
	AddExpectedError(TEXT("Invalid job ID"), EAutomationExpectedErrorFlags::Contains, 1);
	TestEqual(TEXT("invalid ID rejected"), Commandlet->Main(FString::Printf(TEXT("-Job=\"%s\""), *JobPath)), 1);
	TestFalse(TEXT("no marker directory created"), FPaths::DirectoryExists(JobDir / TEXT("other")));

	Job.JobId = MakeJobId();
	TestTrue(TEXT("wrote mismatched job"), SaveJson(Job, JobPath));
	AddExpectedError(TEXT("does not match -Resume"), EAutomationExpectedErrorFlags::Contains, 1);
	TestEqual(TEXT("resume cannot switch jobs"), Commandlet->Main(TEXT("-Resume=") + Id), 1);
	TestFalse(TEXT("other job untouched"), FPaths::DirectoryExists(GetJobDirectory(Job.JobId)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverPathMappingTest,
	"AssetMover.Paths.Mapping",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverPathMappingTest::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("normalize"), AssetMover::NormalizeContentPath(TEXT(" Game\\Castle/ ")), FString(TEXT("/Game/Castle")));
	TestEqual(TEXT("remap"), AssetMover::RemapPackageName(TEXT("/Game/Castle/Level/L_Showcase"), TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/StylArts_Castle")),
		FString(TEXT("/Game/ThirdParty/StylArts_Castle/Level/L_Showcase")));
	TestTrue(TEXT("remap ignores other folders"), AssetMover::RemapPackageName(TEXT("/Game/CastleofEternalMist/Maps/Day"), TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle")).IsEmpty());
	TestEqual(TEXT("actor folder"), AssetMover::GetExternalActorsPath(TEXT("/Game/Castle")), FString(TEXT("/Game/__ExternalActors__/Castle")));
	TestEqual(TEXT("object folder"), AssetMover::GetExternalObjectsPath(TEXT("/Game/ThirdParty/Castle")), FString(TEXT("/Game/__ExternalObjects__/ThirdParty/Castle")));

	// The pack-level folder must be the parent of the engine's per-map folder.
	const FString EngineMapFolder = ULevel::GetExternalActorsPath(TEXT("/Game/Castle/Level/L_Showcase"));
	TestTrue(TEXT("engine per-map actor folder sits under the pack folder"),
		AssetMover::IsUnderContentPath(EngineMapFolder, AssetMover::GetExternalActorsPath(TEXT("/Game/Castle"))));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverRedirectTextTest,
	"AssetMover.Redirects.IniText",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverRedirectTextTest::RunTest(const FString& Parameters)
{
	using AssetMover::ERedirectEdit;
	FString Out;
	FString Error;

	const FString WithSection = TEXT("[Core.System]\r\nPaths=../\r\n\r\n[CoreRedirects]\r\n; comment\r\n+ClassRedirects=(OldName=\"/Script/A.B\",NewName=\"/Script/A.C\")\r\n\r\n[Other]\r\nKey=1\r\n");
	TestTrue(TEXT("adds into the existing section"), AssetMover::AddRedirectToIniText(WithSection, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Out, Error) == ERedirectEdit::Added);
	const int32 LineAt = Out.Find(TEXT("+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)"));
	TestTrue(TEXT("line present"), LineAt != INDEX_NONE);
	TestTrue(TEXT("line before the next section"), LineAt != INDEX_NONE && LineAt < Out.Find(TEXT("[Other]")));
	TestTrue(TEXT("line after the existing entry"), LineAt > Out.Find(TEXT("+ClassRedirects")));
	TestTrue(TEXT("keeps CRLF"), !Out.Replace(TEXT("\r\n"), TEXT("")).Contains(TEXT("\n")));

	FString Again;
	TestTrue(TEXT("second add is a no-op"), AssetMover::AddRedirectToIniText(Out, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::AlreadyPresent);
	TestEqual(TEXT("no-op leaves text unchanged"), Again, Out);

	TestTrue(TEXT("same source to another target conflicts"), AssetMover::AddRedirectToIniText(Out, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Other"), Again, Error) == ERedirectEdit::Conflict);
	TestTrue(TEXT("destination under a redirected path conflicts"), AssetMover::AddRedirectToIniText(Out, TEXT("/Game/Village"), TEXT("/Game/Castle/Village"), Again, Error) == ERedirectEdit::Conflict);
	TestTrue(TEXT("a longer folder name is not a conflict"), AssetMover::AddRedirectToIniText(Out, TEXT("/Game/CastleofEternalMist"), TEXT("/Game/ThirdParty/CastleofEternalMist"), Again, Error) == ERedirectEdit::Added);
	TestTrue(TEXT("moving a moved folder again would chain redirects"), AssetMover::AddRedirectToIniText(Out, TEXT("/Game/ThirdParty/Castle"), TEXT("/Game/Vendor/Castle"), Again, Error) == ERedirectEdit::Conflict);
	TestTrue(TEXT("moving a subfolder of a moved folder would chain redirects"), AssetMover::AddRedirectToIniText(Out, TEXT("/Game/ThirdParty/Castle/Props"), TEXT("/Game/Vendor/Props"), Again, Error) == ERedirectEdit::Conflict);
	TestTrue(TEXT("moving a subfolder of a redirected source conflicts"), AssetMover::AddRedirectToIniText(Out, TEXT("/Game/Castle/Props"), TEXT("/Game/Vendor/Props"), Again, Error) == ERedirectEdit::Conflict);

	const FString UnquotedRedirect = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=/Game/Unquoted/...,NewName=/Game/ThirdParty/Unquoted/,MatchWildcard=true)\n");
	TestTrue(TEXT("unquoted redirect target cannot be chained"), AssetMover::AddRedirectToIniText(UnquotedRedirect, TEXT("/Game/ThirdParty/Unquoted/Sub"), TEXT("/Game/Vendor/Sub"), Again, Error) == ERedirectEdit::Conflict);
	TestTrue(TEXT("unquoted redirect destination conflict is detected"), AssetMover::AddRedirectToIniText(UnquotedRedirect, TEXT("/Game/NewPack"), TEXT("/Game/Unquoted/NewPack"), Again, Error) == ERedirectEdit::Conflict);

	const FString RemovalOnly = TEXT("[CoreRedirects]\n-PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)\n");
	TestTrue(TEXT("a removal line is not treated as already present"), AssetMover::AddRedirectToIniText(RemovalOnly, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	const FString AddedThenRemoved = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)\n-PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)\n");
	TestTrue(TEXT("a redirect removed by a later line is not already present"), AssetMover::AddRedirectToIniText(AddedThenRemoved, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	const FString AddedThenCleared = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)\n!PackageRedirects = ClearArray\n");
	TestTrue(TEXT("a redirect cleared by a later spaced ClearArray is not already present"), AssetMover::AddRedirectToIniText(AddedThenCleared, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	const FString ConflictThenCleared = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true)\n!PackageRedirects = ClearArray\n");
	TestTrue(TEXT("a conflicting redirect cleared by ClearArray does not conflict"), AssetMover::AddRedirectToIniText(ConflictThenCleared, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	// The engine skips a leading '~' before the command character, so "~!" clears like "!".
	const FString ConflictThenTildeCleared = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true)\n~!PackageRedirects=ClearArray\n");
	TestTrue(TEXT("a conflicting redirect cleared by ~!PackageRedirects does not conflict"), AssetMover::AddRedirectToIniText(ConflictThenTildeCleared, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	const FString AddedThenCaretCleared = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)\n^PackageRedirects=InitializeToEmpty\n");
	TestTrue(TEXT("a redirect cleared by ^PackageRedirects=InitializeToEmpty is not already present"), AssetMover::AddRedirectToIniText(AddedThenCaretCleared, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	const FString ConflictThenCaretCleared = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true)\n^PackageRedirects = InitializeToEmpty\n");
	TestTrue(TEXT("a conflicting redirect cleared by ^PackageRedirects=InitializeToEmpty does not conflict"), AssetMover::AddRedirectToIniText(ConflictThenCaretCleared, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	const FString ConflictThenRemoved = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true)\n-PackageRedirects = (OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true)\n");
	TestTrue(TEXT("a conflicting redirect removed by an exact minus line does not conflict"), AssetMover::AddRedirectToIniText(ConflictThenRemoved, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	const FString CaseMismatch = ConflictThenRemoved.Replace(TEXT("-PackageRedirects = (OldName=\"/Game/Castle/"), TEXT("-PackageRedirects = (OldName=\"/Game/castle/"));
	TestEqual(TEXT("Unreal keeps a redirect when the removal differs in case"), AssetMover::ReadPackageRedirectValues(CaseMismatch).Num(), 1);
	TestTrue(TEXT("a case-only difference leaves the conflict active"), AssetMover::AddRedirectToIniText(CaseMismatch, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Conflict);

	const FString TwoSpellings = AddedThenRemoved.Replace(TEXT("-PackageRedirects="), TEXT("+PackageRedirects=(OldName=\"/Game/castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)\n-PackageRedirects="));
	TestEqual(TEXT("Unreal retains the second spelling"), AssetMover::ReadPackageRedirectValues(TwoSpellings).Num(), 1);
	TestTrue(TEXT("the surviving spelling still redirects the pack"), AssetMover::AddRedirectToIniText(TwoSpellings, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::AlreadyPresent);

	const FString MismatchedMinusKeepsConflict = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true)\n-PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=false)\n");
	TestTrue(TEXT("a mismatched minus line does not remove an active redirect"), AssetMover::AddRedirectToIniText(MismatchedMinusKeepsConflict, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Conflict);

	const FString BareSetDoesNotClear = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true)\nPackageRedirects=(OldName=\"/Game/Unrelated/...\",NewName=\"/Game/Moved/Unrelated/\",MatchWildcard=true)\n");
	TestTrue(TEXT("bare PackageRedirects= does not clear earlier entries"), AssetMover::AddRedirectToIniText(BareSetDoesNotClear, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Conflict);

	const FString ClearPlusThenBareSet = TEXT("[CoreRedirects]\n!PackageRedirects=ClearArray\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)\nPackageRedirects=(OldName=\"/Game/Other/...\",NewName=\"/Game/Moved/Other/\",MatchWildcard=true)\n");
	TestTrue(TEXT("bare PackageRedirects= after ClearArray overwrites slot 0 so +Castle must be re-added"),
		AssetMover::AddRedirectToIniText(ClearPlusThenBareSet, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);
	FString ClearPlusIdempotent;
	TestTrue(TEXT("re-added +Castle after bare set is then AlreadyPresent"),
		AssetMover::AddRedirectToIniText(Again, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), ClearPlusIdempotent, Error) == ERedirectEdit::AlreadyPresent);

	const FString PlusThenBareSetNoClear = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)\nPackageRedirects=(OldName=\"/Game/Other/...\",NewName=\"/Game/Moved/Other/\",MatchWildcard=true)\n");
	TestTrue(TEXT("bare PackageRedirects= without ClearArray may overwrite slot 0 so +Castle is re-added"),
		AssetMover::AddRedirectToIniText(PlusThenBareSetNoClear, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);
	FString NoClearIdempotent;
	TestTrue(TEXT("re-added +Castle without ClearArray is then AlreadyPresent"),
		AssetMover::AddRedirectToIniText(Again, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), NoClearIdempotent, Error) == ERedirectEdit::AlreadyPresent);

	const FString OtherSectionOnly = TEXT("[OtherSection]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true)\n");
	TestTrue(TEXT("PackageRedirects outside [CoreRedirects] is ignored"), AssetMover::AddRedirectToIniText(OtherSectionOnly, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	const FString CommentedSectionClear = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true)\n\n[CoreRedirects] // platform overrides\n!PackageRedirects=ClearArray // clear base entries\n");
	TestTrue(TEXT("commented [CoreRedirects] // platform overrides header with !PackageRedirects=ClearArray is recognized"),
		AssetMover::AddRedirectToIniText(CommentedSectionClear, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);
	TestTrue(TEXT("appended redirect lands inside commented [CoreRedirects] section"),
		Again.Find(TEXT("+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/ThirdParty/Castle/\",MatchWildcard=true)")) > Again.Find(TEXT("[CoreRedirects] // platform overrides")));

	const FString CommentedMinusRemovesConflict = TEXT("[CoreRedirects] // project redirects\n+PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true) // old move\n-PackageRedirects=(OldName=\"/Game/Castle/...\",NewName=\"/Game/Other/\",MatchWildcard=true) // undo old move\n");
	TestTrue(TEXT("trailing // comments on + and - redirect lines are stripped before matching"),
		AssetMover::AddRedirectToIniText(CommentedMinusRemovesConflict, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Again, Error) == ERedirectEdit::Added);

	const FString PlainRedirect = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Village\",NewName=\"/Game/ThirdParty/Village\")\n");
	TestTrue(TEXT("a plain redirect into the source also chains"), AssetMover::AddRedirectToIniText(PlainRedirect, TEXT("/Game/ThirdParty/Village"), TEXT("/Game/Vendor/Village"), Again, Error) == ERedirectEdit::Conflict);
	TestTrue(TEXT("a plain redirect out of the source does not"), AssetMover::AddRedirectToIniText(PlainRedirect, TEXT("/Game/Village"), TEXT("/Game/ThirdParty/Village"), Again, Error) == ERedirectEdit::Added);

	const TArray<AssetMover::FRedirectPair> Pairs = AssetMover::GetRedirectsForMove(TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"));
	TestEqual(TEXT("a move needs three redirects"), Pairs.Num(), 3);
	if (Pairs.Num() == 3)
	{
		TestEqual(TEXT("actor packages"), Pairs[1].OldRoot + TEXT(" -> ") + Pairs[1].NewRoot, FString(TEXT("/Game/__ExternalActors__/Castle -> /Game/__ExternalActors__/ThirdParty/Castle")));
		TestEqual(TEXT("object packages"), Pairs[2].OldRoot + TEXT(" -> ") + Pairs[2].NewRoot, FString(TEXT("/Game/__ExternalObjects__/Castle -> /Game/__ExternalObjects__/ThirdParty/Castle")));
	}

	const FString NoSection = TEXT("[Core.System]\nPaths=../\n");
	TestTrue(TEXT("creates the section"), AssetMover::AddRedirectToIniText(NoSection, TEXT("/Game/Castle"), TEXT("/Game/ThirdParty/Castle"), Out, Error) == ERedirectEdit::Added);
	TestTrue(TEXT("section added"), Out.Contains(TEXT("[CoreRedirects]\n+PackageRedirects=")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverTextScanTest,
	"AssetMover.Files.TextScan",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverTextScanTest::RunTest(const FString& Parameters)
{
	auto ToBytes = [](const char* Text)
	{
		TArray<uint8> Bytes;
		Bytes.Append(reinterpret_cast<const uint8*>(Text), FCStringAnsi::Strlen(Text));
		return Bytes;
	};
	TestEqual(TEXT("narrow text"), AssetMover::CountTextOccurrences(ToBytes("xx/Game/Castle/Mesh yy /Game/Castle/Tex"), TEXT("/Game/Castle/")), 2);
	TestEqual(TEXT("no partial match"), AssetMover::CountTextOccurrences(ToBytes("/Game/CastleofEternalMist/Map"), TEXT("/Game/Castle/")), 0);

	TArray<uint8> Wide;
	for (const TCHAR Char : FString(TEXT("ab/Game/Castle/X")))
	{
		Wide.Add(static_cast<uint8>(Char & 0xFF));
		Wide.Add(static_cast<uint8>((Char >> 8) & 0xFF));
	}
	TestEqual(TEXT("UTF-16 text"), AssetMover::CountTextOccurrences(Wide, TEXT("/Game/Castle/")), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverClassTest,
	"AssetMover.Classes.Ordering",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverClassTest::RunTest(const FString& Parameters)
{
	TestTrue(TEXT("Niagara system"), AssetMover::IsVfxClass(TEXT("NiagaraSystem")));
	TestTrue(TEXT("Cascade"), AssetMover::IsVfxClass(TEXT("ParticleSystem")));
	TestFalse(TEXT("material"), AssetMover::IsVfxClass(TEXT("Material")));
	TestEqual(TEXT("structs first"), AssetMover::GetResavePriority(TEXT("UserDefinedStruct")), 0);
	TestEqual(TEXT("enums first"), AssetMover::GetResavePriority(TEXT("UserDefinedEnum")), 0);
	TestEqual(TEXT("blueprints after"), AssetMover::GetResavePriority(TEXT("Blueprint")), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverLoadProblemTest,
	"AssetMover.Logs.LoadProblems",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverLoadProblemTest::RunTest(const FString& Parameters)
{
	TestTrue(TEXT("any error"), AssetMover::IsLoadProblem(ELogVerbosity::Error, TEXT("LogTexture")));
	TestTrue(TEXT("linker warning"), AssetMover::IsLoadProblem(ELogVerbosity::Warning, TEXT("LogLinker")));
	TestTrue(TEXT("struct mismatch warning"), AssetMover::IsLoadProblem(ELogVerbosity::Warning, TEXT("LogClass")));
	TestTrue(TEXT("map check: data dropped on load"), AssetMover::IsLoadProblem(ELogVerbosity::Warning, TEXT("MapCheck")));
	TestTrue(TEXT("load errors: objects not created"), AssetMover::IsLoadProblem(ELogVerbosity::Warning, TEXT("LoadErrors")));
	TestFalse(TEXT("brush warning a resave fixes"), AssetMover::IsLoadProblem(ELogVerbosity::Warning, TEXT("LogBrush")));
	TestFalse(TEXT("unrelated warning"), AssetMover::IsLoadProblem(ELogVerbosity::Warning, TEXT("LogTexture")));
	TestFalse(TEXT("display output"), AssetMover::IsLoadProblem(ELogVerbosity::Display, TEXT("LogLinker")));

	const FString LogFile = FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests/load-problems.log");
	FFileHelper::SaveStringToFile(FString(
		TEXT("LogWindows: Failed to load 'aqProf.dll' (GetLastError=126)\n")
		TEXT("[2026.10.29-01.05.45:286][  0]LogContentCommandlet: Display: Loading /Game/X\n")
		TEXT("[2026.10.29-01.05.45:300][  0]LogTexture: Warning: Mip size is odd\n")
		TEXT("[2026.10.29-01.05.45:301][  0]LogLinker: Warning: [AssetLog] Missing import /Game/Gone\n")
		TEXT("[2026.10.29-01.05.46:000][  0]LogInit: Display: LogLinker: Warning: [AssetLog] Missing import /Game/Gone\n")),
		*LogFile);
	const TArray<FString> Problems = AssetMover::FindLoadProblemsInLog(LogFile, 10);
	TestEqual(TEXT("one problem line, summary repeat ignored"), Problems.Num(), 1);
	if (Problems.Num() == 1)
	{
		TestTrue(TEXT("the linker warning"), Problems[0].StartsWith(TEXT("LogLinker: Warning:")));
	}
	IFileManager::Get().Delete(*LogFile, false, true, true);

	const TArray<FString> Unreadable = AssetMover::FindLoadProblemsInLog(LogFile, 10);
	TestEqual(TEXT("a missing log is a problem, never a clean log"), Unreadable.Num(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverChildLogEndTest,
	"AssetMover.Logs.ChildLogEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverChildLogEndTest::RunTest(const FString& Parameters)
{
	// Lines as UE 5.8 writes them at the end of a ResavePackages run.
	const FString Clean = TEXT(
		"[2026.12.03-01.49.53:383][  0]LogCore: Engine exit requested (reason: Commandlet ResavePackagesCommandlet_0 finished execution (result 0))\r\n"
		"[2026.12.03-01.49.53:399][  0]LogInit: Display: Success - 0 error(s), 85 warning(s)\r\n"
		"[2026.12.03-01.49.54:526][  0]LogExit: Exiting.\r\n"
		"[2026.12.03-01.49.54:562][  0]Log file closed, 12/02/26 18:49:54\r\n");
	const AssetMover::FChildLogEnd CleanEnd = AssetMover::ParseChildLogEnd(Clean);
	TestTrue(TEXT("commandlet finished"), CleanEnd.bCommandletFinished);
	TestEqual(TEXT("its result"), CleanEnd.CommandletResult, 0);
	TestTrue(TEXT("engine shut down"), CleanEnd.bEngineExited);
	TestTrue(TEXT("log closed"), CleanEnd.bLogClosed);

	const AssetMover::FChildLogEnd Failed = AssetMover::ParseChildLogEnd(TEXT("LogCore: Engine exit requested (reason: Commandlet X_0 finished execution (result 3))\n"));
	TestTrue(TEXT("failed commandlet finished"), Failed.bCommandletFinished);
	TestEqual(TEXT("failed result"), Failed.CommandletResult, 3);
	TestFalse(TEXT("no shutdown yet"), Failed.bEngineExited);
	TestFalse(TEXT("log still open"), Failed.bLogClosed);

	const AssetMover::FChildLogEnd Negative = AssetMover::ParseChildLogEnd(TEXT("finished execution (result -1))\nLogExit: Exiting.\n"));
	TestEqual(TEXT("negative result"), Negative.CommandletResult, -1);

	const AssetMover::FChildLogEnd Killed = AssetMover::ParseChildLogEnd(TEXT("LogContentCommandlet: Display: Loading /Game/X\nLogExit: Exiting.\n"));
	TestFalse(TEXT("killed mid-run: no end-of-run line"), Killed.bCommandletFinished);
	TestFalse(TEXT("an exit line without the end-of-run line does not count"), Killed.bEngineExited);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverStreamScanTest, "AssetMover.Files.StreamedTextScan",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverStreamScanTest::RunTest(const FString& Parameters)
{
	const FString File = FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests/streamed-scan.bin");
	IFileManager::Get().MakeDirectory(*FPaths::GetPath(File), true);
	ON_SCOPE_EXIT { IFileManager::Get().Delete(*File); };
	TArray<uint8> Bytes;
	Bytes.SetNumZeroed(1024 * 1024 - 3);
	const FString Needle = TEXT("/Game/P\u00e4ck/");
	const FTCHARToUTF16 Wide(*Needle);
	for (int32 Index = 0; Index < Wide.Length(); ++Index)
	{
		Bytes.Add(static_cast<uint8>(Wide.Get()[Index]));
		Bytes.Add(static_cast<uint8>(Wide.Get()[Index] >> 8));
	}
	TestTrue(TEXT("wrote a match across the chunk boundary"), FFileHelper::SaveArrayToFile(Bytes, *File));
	bool bFound = false;
	TestTrue(TEXT("the file is readable"), AssetMover::FTextSearch(Needle).SearchFile(File, bFound));
	TestTrue(TEXT("a UTF-16 match spans both chunks"), bFound);
	TestTrue(TEXT("an absent needle can be scanned"), AssetMover::FTextSearch(TEXT("/Game/Other/")).SearchFile(File, bFound));
	TestFalse(TEXT("an absent needle does not match"), bFound);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverReferenceRetentionTest, "AssetMover.Files.ReferenceRetention",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverReferenceRetentionTest::RunTest(const FString& Parameters)
{
	AssetMover::FPackageReferences Before;
	Before.Imports.Add(TEXT("/Game/Moved/MI_Material.MI_Material"));
	Before.Exports.Add(TEXT("/Game/Moved/Map.Map:PersistentLevel.TestActor"));
	Before.SoftPackages.Add(TEXT("/Game/Soft/Animation"));
	const AssetMover::FPackageReferences Preserved = Before;
	FString Error;
	TestTrue(TEXT("unchanged identities are accepted"), AssetMover::CheckPreservedReferences(Before, Preserved, Error));
	for (TSet<FName> AssetMover::FPackageReferences::* Field : { &AssetMover::FPackageReferences::Imports,
		&AssetMover::FPackageReferences::Exports, &AssetMover::FPackageReferences::SoftPackages })
	{
		AssetMover::FPackageReferences Damaged = Preserved;
		(Damaged.*Field).Reset();
		TestFalse(TEXT("a dropped serialized identity prevents acceptance"), AssetMover::CheckPreservedReferences(Before, Damaged, Error));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverMetadataMigrationTest, "AssetMover.Files.MetadataMigration",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverMetadataMigrationTest::RunTest(const FString& Parameters)
{
	const FSoftObjectPath MetadataClass(TEXT("/Script/CoreUObject.MetaData"));
	AssetMover::FPackageReferences After;
	FString Error;
	for (const TCHAR* Path : { TEXT("/Game/Pack/Asset.PackageMetaData"), TEXT("/Game/Pack/Asset.MetaData") })
	{
		AssetMover::FPackageReferences Before;
		Before.RecordExport(FSoftObjectPath(Path), MetadataClass, FName(Path));
		After.bHasInlineMetadata = false;
		TestFalse(TEXT("legacy metadata requires a replacement metadata section"), AssetMover::CheckPreservedReferences(Before, After, Error));
		After.bHasInlineMetadata = true;
		TestTrue(TEXT("legacy metadata can migrate into the package header"), AssetMover::CheckPreservedReferences(Before, After, Error));
	}

	AssetMover::FPackageReferences Before;
	const TCHAR* AssetPath = TEXT("/Game/Pack/Asset.PackageMetaData");
	Before.RecordExport(FSoftObjectPath(AssetPath), FSoftObjectPath(TEXT("/Script/Engine.DataAsset")), FName(AssetPath));
	TestFalse(TEXT("a regular asset named PackageMetaData must survive"), AssetMover::CheckPreservedReferences(Before, After, Error));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverPackageSnapshotTest, "AssetMover.Recovery.PackageSnapshot",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverPackageSnapshotTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / MakeJobId());
	ON_SCOPE_EXIT { Files.DeleteDirectory(*Root, false, true); };
	const FString Live = Root / TEXT("Live");
	const FString Snapshot = Root / TEXT("Snapshot");
	const FString Asset = Live / TEXT("Mesh.uasset");
	const FString Art = Live / TEXT("Mesh.fbx");
	const FString Bulk = Live / TEXT("Mesh.m.ubulk");
	FString Error, Text;
	TestTrue(TEXT("wrote original package"), WriteTextAtomically(Asset, TEXT("asset")) && WriteTextAtomically(Bulk, TEXT("bulk")));
	TestTrue(TEXT("wrote source art"), WriteTextAtomically(Art, TEXT("old")));
	TestTrue(TEXT("took snapshot"), SnapshotPackage(Asset, Snapshot, Error));
	TestFalse(TEXT("source art is outside the snapshot"), Files.FileExists(*(Snapshot / TEXT("Files/Mesh.fbx"))));
	TestTrue(TEXT("simulated an interrupted save"), WriteTextAtomically(Asset, TEXT("partial")) && Files.Delete(*Bulk)
		&& WriteTextAtomically(Live / TEXT("Mesh.uexp"), TEXT("partial")));
	TestTrue(TEXT("edited source art and added notes"), WriteTextAtomically(Art, TEXT("edit")) && WriteTextAtomically(Live / TEXT("Mesh.txt"), TEXT("keep")));
	TestTrue(TEXT("recovered package"), RecoverPackageSnapshot(Snapshot, { Live }, Error));
	TestTrue(TEXT("restored header"), FFileHelper::LoadFileToString(Text, *Asset) && Text == TEXT("asset"));
	TestTrue(TEXT("restored memory-mapped bulk data"), FFileHelper::LoadFileToString(Text, *Bulk) && Text == TEXT("bulk"));
	TestFalse(TEXT("removed new exports"), Files.FileExists(*(Live / TEXT("Mesh.uexp"))));
	TestTrue(TEXT("kept source art changes"), FFileHelper::LoadFileToString(Text, *Art) && Text == TEXT("edit"));
	TestTrue(TEXT("kept new notes"), FFileHelper::LoadFileToString(Text, *(Live / TEXT("Mesh.txt"))) && Text == TEXT("keep"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverResumePublishedMoveTest, "AssetMover.Recovery.ResumePublishedMove",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverResumePublishedMoveTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString Root = FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / MakeJobId();
	ON_SCOPE_EXIT { Files.DeleteDirectory(*Root, false, true); };
	const FString From = Root / TEXT("Source");
	const FString To = Root / TEXT("Destination");
	const FString Marker = To + TEXT(".assetmover-publish");
	const FString RelativeFile = TEXT("Nested/Package.bin");
	TArray<uint8> Original;
	Original.Init(0x42, 64 * 1024 + 1);
	FString Error;
	if (!TestTrue(TEXT("created source folder"), Files.MakeDirectory(*(From / TEXT("Nested")), true))
		|| !TestTrue(TEXT("wrote non-empty source file"), FFileHelper::SaveArrayToFile(Original, *(From / RelativeFile)))
		|| !TestTrue(TEXT("published destination copy"), CopyDirectory(From, To, Error))
		|| !TestTrue(TEXT("wrote publish marker"), WriteTextAtomically(Marker, From)))
	{
		return false;
	}

	TArray<uint8> Changed = Original;
	Changed.Last() = 0x17;
	if (!TestTrue(TEXT("changed destination without changing its size"), FFileHelper::SaveArrayToFile(Changed, *(To / RelativeFile))))
	{
		return false;
	}
	TestFalse(TEXT("resume rejects a changed copy"), MoveDirectory(From, To, Error));
	TestTrue(TEXT("source was kept"), Files.FileExists(*(From / RelativeFile)));
	TestTrue(TEXT("pending move was kept"), HasPendingDirectoryMove(From, To));
#if PLATFORM_LINUX
	TestFalse(TEXT("a different source differing only in case cannot claim the journal"), HasPendingDirectoryMove(From.ToLower(), To));
#endif
	TArray<uint8> Published;
	TestTrue(TEXT("changed destination was kept"), FFileHelper::LoadFileToArray(Published, *(To / RelativeFile)) && Published == Changed);

	if (!TestTrue(TEXT("restored identical copy"), FFileHelper::SaveArrayToFile(Original, *(To / RelativeFile))))
	{
		return false;
	}
	Error.Reset();
	TestTrue(TEXT("resume completes with identical files"), MoveDirectory(From, To, Error));
	TestFalse(TEXT("source was retired"), Files.DirectoryExists(*From));
	TestFalse(TEXT("retired source was removed"), Files.DirectoryExists(*(From + TEXT(".assetmover-retired"))));
	TestFalse(TEXT("publish marker was removed"), Files.FileExists(*Marker));
	TestTrue(TEXT("destination bytes were retained"), FFileHelper::LoadFileToArray(Published, *(To / RelativeFile)) && Published == Original);

	// Simulate a crash after retirement and partial cleanup. The published copy subsequently changed.
	const FString Retired = From + TEXT(".assetmover-retired");
	TestTrue(TEXT("restored a remaining retired file"), FFileHelper::SaveArrayToFile(Original, *(Retired / RelativeFile)));
	TestTrue(TEXT("restored publish marker"), WriteTextAtomically(Marker, From));
	TestTrue(TEXT("another file already cleaned up"), WriteTextAtomically(To / TEXT("Other.bin"), TEXT("other")));
	TestTrue(TEXT("published file changed after retirement"), FFileHelper::SaveArrayToFile(Changed, *(To / RelativeFile)));
	TestFalse(TEXT("resume preserves the last original copy"), MoveDirectory(From, To, Error));
	TestTrue(TEXT("retired bytes survive"), FFileHelper::LoadFileToArray(Published, *(Retired / RelativeFile)) && Published == Original);
	TestTrue(TEXT("journal still exists"), HasPendingDirectoryMove(From, To));
	TestTrue(TEXT("repaired the published file"), FFileHelper::SaveArrayToFile(Original, *(To / RelativeFile)));
	TestTrue(TEXT("partial cleanup resumes once remaining files match"), MoveDirectory(From, To, Error));
	TestFalse(TEXT("retired directory is gone"), Files.DirectoryExists(*Retired));
	TestFalse(TEXT("journal is gone"), HasPendingDirectoryMove(From, To));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAssetMoverRollbackRedirectTest, "AssetMover.Recovery.OwnedRedirects",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverRollbackRedirectTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	const FString Root = FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / MakeJobId();
	ON_SCOPE_EXIT { IFileManager::Get().DeleteDirectory(*Root, false, true); };
	const FString BeforePath = Root / TEXT("Before.ini");
	const FString CurrentPath = Root / TEXT("Current.ini");
	const FString Existing = MakeRedirectLine(TEXT("/Game/Keep"), TEXT("/Game/Moved/Keep"));
	const FString Added = MakeRedirectLine(TEXT("/Game/Pack"), TEXT("/Game/Moved/Pack"));
	const FString Original = TEXT("[CoreRedirects]\r\n") + Existing + TEXT("\r\n");
	TestTrue(TEXT("stored the original configuration"), WriteTextAtomically(BeforePath, Original));
	TestTrue(TEXT("stored the updated configuration"), WriteTextAtomically(CurrentPath, Original + Added + TEXT("\r\n\r\n[Other]\r\nKeep=1\r\n")));
	const TArray<FRedirectPair> Redirects = { { TEXT("/Game/Keep"), TEXT("/Game/Moved/Keep") }, { TEXT("/Game/Pack"), TEXT("/Game/Moved/Pack") } };
	FString Error, Current;
	TestTrue(TEXT("the job's redirect can be removed"), RemoveOwnedRedirects(CurrentPath, BeforePath, Redirects, true, Error));
	TestTrue(TEXT("read the result"), FFileHelper::LoadFileToString(Current, *CurrentPath));
	TestTrue(TEXT("the preexisting redirect survives"), Current.Contains(Existing));
	TestTrue(TEXT("unrelated changes and line endings survive"), Current.Contains(TEXT("[Other]\r\nKeep=1")));
	TestFalse(TEXT("the job-owned redirect was removed"), Current.Contains(Added));

	// Pre-ClearArray inactive redirects are preserved and never falsely reported as edited during rollback.
	const FString BeforeClearPath = Root / TEXT("BeforeClear.ini");
	const FString CurrentClearPath = Root / TEXT("CurrentClear.ini");
	const FString PreClearOldStyle = TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\", NewName=\"/Game/Moved/Pack/\", MatchWildcard=true)");
	const FString BeforeClear = TEXT("[CoreRedirects]\n") + PreClearOldStyle + TEXT("\n!PackageRedirects = ClearArray\n");
	TestTrue(TEXT("wrote BeforeClear"), WriteTextAtomically(BeforeClearPath, BeforeClear));
	TestTrue(TEXT("wrote CurrentClear"), WriteTextAtomically(CurrentClearPath, BeforeClear + Added + TEXT("\n")));
	const TArray<FRedirectPair> PackOnly = { { TEXT("/Game/Pack"), TEXT("/Game/Moved/Pack") } };
	TestTrue(TEXT("rollback ignores pre-ClearArray entry and removes only post-clear redirect"),
		RemoveOwnedRedirects(CurrentClearPath, BeforeClearPath, PackOnly, true, Error));
	FString AfterClear;
	TestTrue(TEXT("read AfterClear"), FFileHelper::LoadFileToString(AfterClear, *CurrentClearPath));
	TestTrue(TEXT("pre-clear line survived"), AfterClear.Contains(PreClearOldStyle));
	TestFalse(TEXT("post-clear job redirect was removed"), AfterClear.Contains(Added));

	// UE 5.8.4 ^PackageRedirects=InitializeToEmpty clears prior entries identically to '!'.
	const FString BeforeCaretPath = Root / TEXT("BeforeCaret.ini");
	const FString CurrentCaretPath = Root / TEXT("CurrentCaret.ini");
	const FString BeforeCaret = TEXT("[CoreRedirects]\n") + PreClearOldStyle + TEXT("\n^PackageRedirects=InitializeToEmpty\n");
	TestTrue(TEXT("wrote BeforeCaret"), WriteTextAtomically(BeforeCaretPath, BeforeCaret));
	TestTrue(TEXT("wrote CurrentCaret"), WriteTextAtomically(CurrentCaretPath, BeforeCaret + Added + TEXT("\n")));
	TestTrue(TEXT("rollback ignores pre-^PackageRedirects entry and removes only post-clear redirect"),
		RemoveOwnedRedirects(CurrentCaretPath, BeforeCaretPath, PackOnly, true, Error));
	FString AfterCaret;
	TestTrue(TEXT("read AfterCaret"), FFileHelper::LoadFileToString(AfterCaret, *CurrentCaretPath));
	TestTrue(TEXT("pre-caret line survived"), AfterCaret.Contains(PreClearOldStyle));
	TestFalse(TEXT("post-caret job redirect was removed"), AfterCaret.Contains(Added));

	// Pre-existing + then - pair (without ClearArray) is also ignored by rollback; only the job's appended active redirect is removed.
	const FString BeforeMinusPath = Root / TEXT("BeforeMinus.ini");
	const FString CurrentMinusPath = Root / TEXT("CurrentMinus.ini");
	const FString RemovedOld = TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/OldDest/Pack/\",MatchWildcard=true)");
	const FString MinusOld = TEXT("-PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/OldDest/Pack/\",MatchWildcard=true)");
	const FString BeforeMinus = TEXT("[CoreRedirects]\n") + RemovedOld + TEXT("\n") + MinusOld + TEXT("\n");
	TestTrue(TEXT("wrote BeforeMinus"), WriteTextAtomically(BeforeMinusPath, BeforeMinus));
	TestTrue(TEXT("wrote CurrentMinus"), WriteTextAtomically(CurrentMinusPath, BeforeMinus + Added + TEXT("\n")));
	TestTrue(TEXT("rollback ignores removed +/- pair and removes only active job redirect"),
		RemoveOwnedRedirects(CurrentMinusPath, BeforeMinusPath, PackOnly, true, Error));
	FString AfterMinus;
	TestTrue(TEXT("read AfterMinus"), FFileHelper::LoadFileToString(AfterMinus, *CurrentMinusPath));
	TestTrue(TEXT("pre-existing +/- lines survived"), AfterMinus.Contains(RemovedOld) && AfterMinus.Contains(MinusOld));
	TestFalse(TEXT("job redirect removed after +/- pair"), AfterMinus.Contains(Added));

	// Appending a bare PackageRedirects= or a mismatched -PackageRedirects= after the move must NOT hide the job's active redirect on rollback.
	const FString BeforeTrickyPath = Root / TEXT("BeforeTricky.ini");
	const FString CurrentTrickyPath = Root / TEXT("CurrentTricky.ini");
	const FString BareLine = TEXT("PackageRedirects=(OldName=\"/Game/Foo\",NewName=\"/Game/Bar\")");
	const FString MismatchedMinus = TEXT("-PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/Pack/\",MatchWildcard=false)");
	TestTrue(TEXT("wrote BeforeTricky"), WriteTextAtomically(BeforeTrickyPath, TEXT("[CoreRedirects]\n")));
	TestTrue(TEXT("wrote CurrentTricky"), WriteTextAtomically(CurrentTrickyPath,
		TEXT("[CoreRedirects]\n") + Added + TEXT("\n") + BareLine + TEXT("\n") + MismatchedMinus + TEXT("\n")));
	bool bWouldChange = false;
	TestTrue(TEXT("dry-check detects job redirect despite bare and mismatched minus lines"),
		RemoveOwnedRedirects(CurrentTrickyPath, BeforeTrickyPath, PackOnly, false, Error, &bWouldChange) && bWouldChange);
	TestTrue(TEXT("rollback removes job redirect despite bare and mismatched minus lines"),
		RemoveOwnedRedirects(CurrentTrickyPath, BeforeTrickyPath, PackOnly, true, Error, &bWouldChange) && bWouldChange);
	FString AfterTricky;
	TestTrue(TEXT("read AfterTricky"), FFileHelper::LoadFileToString(AfterTricky, *CurrentTrickyPath));
	TestFalse(TEXT("job redirect was removed"), AfterTricky.Contains(Added));
	TestTrue(TEXT("bare and unrelated minus lines preserved"), AfterTricky.Contains(BareLine) && AfterTricky.Contains(MismatchedMinus));

	// Once removed, a second dry-check reports bWouldChange == false (allowing rollback with read-only DefaultEngine.ini).
	bWouldChange = true;
	TestTrue(TEXT("already-removed redirect reports no INI changes needed"),
		RemoveOwnedRedirects(CurrentTrickyPath, BeforeTrickyPath, PackOnly, false, Error, &bWouldChange) && !bWouldChange);

	const FString CaseMinus = TEXT("-") + Added.Mid(1).Replace(TEXT("/Game/Pack/"), TEXT("/Game/pack/"));
	TestTrue(TEXT("wrote differently cased removal"), WriteTextAtomically(CurrentTrickyPath, TEXT("[CoreRedirects]\n") + Added + TEXT("\n") + CaseMinus + TEXT("\n")));
	TestTrue(TEXT("a differently cased removal does not hide the job's redirect"),
		RemoveOwnedRedirects(CurrentTrickyPath, BeforeTrickyPath, PackOnly, true, Error, &bWouldChange) && bWouldChange);
	TestTrue(TEXT("only the user's removal survives"), FFileHelper::LoadFileToString(AfterTricky, *CurrentTrickyPath)
		&& AfterTricky.Equals(TEXT("[CoreRedirects]\n") + CaseMinus + TEXT("\n"), ESearchCase::CaseSensitive));
	TestTrue(TEXT("changed only the case of the job's redirect"), WriteTextAtomically(CurrentTrickyPath, TEXT("[CoreRedirects]\n") + Added.ToLower() + TEXT("\n")));
	TestFalse(TEXT("rollback refuses a case-only edit"), RemoveOwnedRedirects(CurrentTrickyPath, BeforeTrickyPath, PackOnly, true, Error));

	// Pre-existing Generated redirect followed by bare PackageRedirects= in Before causes AddRedirectToIniText to append
	// a duplicate Generated line; RemoveOwnedRedirects must remove ONLY the appended duplicate and preserve Before's line.
	const FString BeforeBareDupPath = Root / TEXT("BeforeBareDup.ini");
	const FString CurrentBareDupPath = Root / TEXT("CurrentBareDup.ini");
	const FString BeforeBareDup = TEXT("[CoreRedirects] // platform overrides\n") + Added + TEXT("\n") + BareLine + TEXT("\n");
	FString CurrentBareDupText;
	TestTrue(TEXT("AddRedirectToIniText appends duplicate after bare PackageRedirects="),
		AddRedirectToIniText(BeforeBareDup, TEXT("/Game/Pack"), TEXT("/Game/Moved/Pack"), CurrentBareDupText, Error) == ERedirectEdit::Added);
	TestTrue(TEXT("wrote BeforeBareDup"), WriteTextAtomically(BeforeBareDupPath, BeforeBareDup));
	TestTrue(TEXT("wrote CurrentBareDup"), WriteTextAtomically(CurrentBareDupPath, CurrentBareDupText));
	bWouldChange = false;
	TestTrue(TEXT("RemoveOwnedRedirects removes only appended duplicate after bare PackageRedirects="),
		RemoveOwnedRedirects(CurrentBareDupPath, BeforeBareDupPath, PackOnly, true, Error, &bWouldChange) && bWouldChange);
	FString AfterBareDup;
	TestTrue(TEXT("read AfterBareDup"), FFileHelper::LoadFileToString(AfterBareDup, *CurrentBareDupPath));
	TestEqual(TEXT("pre-existing Generated line before bare PackageRedirects= is preserved intact"), AfterBareDup, BeforeBareDup);
	bWouldChange = true;
	TestTrue(TEXT("second RemoveOwnedRedirects check does not touch pre-existing Generated line"),
		RemoveOwnedRedirects(CurrentBareDupPath, BeforeBareDupPath, PackOnly, false, Error, &bWouldChange) && !bWouldChange);

	// A [CoreRedirects] section the move created is removed with its last redirect, so the file is byte for byte as before; a
	// section that was there before, or one someone wrote in since, stays.
	{
		const TArray<FRedirectPair> MoveRedirects = GetRedirectsForMove(TEXT("/Game/Pack"), TEXT("/Game/Moved/Pack"));
		const auto AddAll = [&](const FString& Text)
		{
			FString Result = Text;
			for (const FRedirectPair& Pair : MoveRedirects)
			{
				FString Next, AddError;
				TestTrue(TEXT("added a move redirect"), AddRedirectToIniText(Result, Pair.OldRoot, Pair.NewRoot, Next, AddError) == ERedirectEdit::Added);
				Result = Next;
			}
			return Result;
		};
		const auto RoundTrip = [&](const TCHAR* Name, const FString& BeforeText, const FString& CurrentText)
		{
			const FString BeforeFile = Root / (FString(Name) + TEXT("-before.ini"));
			const FString CurrentFile = Root / (FString(Name) + TEXT("-current.ini"));
			FString Result, RemoveError;
			TestTrue(TEXT("wrote the before file"), FFileHelper::SaveStringToFile(BeforeText, *BeforeFile));
			TestTrue(TEXT("wrote the current file"), FFileHelper::SaveStringToFile(CurrentText, *CurrentFile));
			TestTrue(TEXT("removed the move's redirects"), RemoveOwnedRedirects(CurrentFile, BeforeFile, MoveRedirects, true, RemoveError));
			FFileHelper::LoadFileToString(Result, *CurrentFile);
			return Result;
		};

		const FString NoSection = TEXT("[/Script/EngineSettings.GameMapsSettings]\r\nGameDefaultMap=/Game/Map\r\n");
		TestEqual(TEXT("a section the move created is removed"), RoundTrip(TEXT("created"), NoSection, AddAll(NoSection)), NoSection);

		const FString LaterSection = AddAll(NoSection) + TEXT("\r\n[Other]\r\nKeep=1\r\n");
		TestEqual(TEXT("a created section followed by a later one is removed"), RoundTrip(TEXT("created-mid"), NoSection, LaterSection),
			NoSection + TEXT("\r\n[Other]\r\nKeep=1\r\n"));

		TestEqual(TEXT("an empty file stays empty"), RoundTrip(TEXT("empty"), FString(), AddAll(FString())), FString());

		const FString BlankEnd = NoSection + TEXT("\r\n");
		TestEqual(TEXT("trailing blank lines come back"), RoundTrip(TEXT("blank-end"), BlankEnd, AddAll(BlankEnd)), BlankEnd);

		const FString NoFinalNewline = TEXT("[/Script/Engine.Engine]\r\nKeep=1");
		TestEqual(TEXT("a file without a final newline stays without one"),
			RoundTrip(TEXT("no-newline"), NoFinalNewline, AddAll(NoFinalNewline)), NoFinalNewline);

		const FString LfOnly = TEXT("[/Script/Engine.Engine]\nKeep=1\n\n\n");
		TestEqual(TEXT("LF files and several blank lines come back"), RoundTrip(TEXT("lf"), LfOnly, AddAll(LfOnly)), LfOnly);

		const FString EmptySection = NoSection + TEXT("\r\n[CoreRedirects]\r\n");
		TestTrue(TEXT("a section that was there before stays"), RoundTrip(TEXT("kept"), EmptySection, AddAll(EmptySection)).Contains(TEXT("[CoreRedirects]")));

		const FString WithComment = AddAll(NoSection).Replace(TEXT("[CoreRedirects]\r\n"), TEXT("[CoreRedirects]\r\n; written by hand\r\n"));
		TestTrue(TEXT("a section with anything else in it stays"), RoundTrip(TEXT("comment"), NoSection, WithComment).Contains(TEXT("; written by hand")));
	}

	TestTrue(TEXT("generated IDs are valid and unique"), IsValidJobId(MakeJobId()) && MakeJobId() != MakeJobId());
	TestFalse(TEXT("path traversal is invalid in an ID"), IsValidJobId(TEXT("../other")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverFindingsTest,
	"AssetMover.Text.Findings",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverFindingsTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover::Text;
	FAssetMoverReport Report;
	Report.Status = TEXT("succeeded_with_warnings");
	Report.Job.Source = TEXT("/Game/Castle");
	Report.Job.Destination = TEXT("/Game/ThirdParty/Castle");
	const FString Actors = TEXT("/Game/__ExternalActors__/ThirdParty/Castle/Maps/Castle_Demo");
	Report.ActorFilesNotRehomed.Add(Actors + TEXT("/3F/K2/0A1B (skipped_errors: Needs /Game/Castle/Blueprints/BP_Torch.BP_Torch_C, which is missing)"));
	Report.ActorFilesNotRehomed.Add(Actors + TEXT("/7C/1D/9E44 (skipped_errors: Needs /Game/Castle/Blueprints/BP_Torch.BP_Torch_C, which is missing)"));
	Report.ActorFilesNotRehomed.Add(Actors + TEXT("/B8/33/0F2D (skipped_errors: Needs /Game/Castle/Blueprints/BP_Banner.BP_Banner_C, which is missing)"));

	const TArray<FFinding> Findings = DescribeFindings(Report);
	const FFinding* Group = Findings.FindByPredicate([](const FFinding& Finding) { return Finding.Title.Contains(TEXT("Castle_Demo")); });
	if (TestNotNull(TEXT("actor files are grouped by their map"), Group))
	{
		TestEqual(TEXT("title counts the actors"), Group->Title, FString(TEXT("3 actors won't appear in Castle_Demo")));
		TestEqual(TEXT("one row per actor file"), Group->Items.Num(), 3);
		TestTrue(TEXT("says what they need"), Group->Detail.Contains(TEXT("BP_Torch")) && Group->Detail.Contains(TEXT("BP_Banner")));
		TestTrue(TEXT("says it is not new"), Group->Detail.Contains(TEXT("already missing before the move")));
		TestTrue(TEXT("a warning, not an error"), Group->Severity == ESeverity::Warning);
	}
	TestTrue(TEXT("headline counts what to look at"), GetHeadline(Report).Contains(TEXT("1 thing to look at")));
	TestTrue(TEXT("a finished move has no project state"), GetProjectState(Report).IsEmpty());

	FAssetMoverReport Stopped = Report;
	Stopped.Status = TEXT("stopped");
	Stopped.ActorFilesNotRehomed.Reset();
	FAssetMoverStage& Move = Stopped.Stages.AddDefaulted_GetRef();
	Move.Name = TEXT("Move");
	Move.Status = TEXT("done");
	FAssetMoverStage& Resave = Stopped.Stages.AddDefaulted_GetRef();
	Resave.Name = TEXT("ResaveAssets");
	Resave.Status = TEXT("stopped");
	TestTrue(TEXT("a stopped move can be resumed"), CanResume(Stopped));
	TestFalse(TEXT("a stopped move without a backup can't be restored"), CanRestore(Stopped));
	TestTrue(TEXT("the project state says where the files are"), GetProjectState(Stopped).Contains(TEXT("/Game/ThirdParty/Castle")));

	// A rollback that stopped part way can only be finished as a rollback, and says where the replaced files are.
	FAssetMoverReport RollingBack = Stopped;
	RollingBack.Status = TEXT("failed");
	RollingBack.Job.JobId = TEXT("20261205-120000-00000000000000000000000000000000");
	FAssetMoverStage& Rollback = RollingBack.Stages.AddDefaulted_GetRef();
	Rollback.Name = TEXT("Rollback");
	Rollback.Status = TEXT("failed");
	TestTrue(TEXT("a started rollback is a rollback"), IsRollback(RollingBack));
	TestFalse(TEXT("a started rollback can't be resumed as a move"), CanResume(RollingBack));
	TestTrue(TEXT("the headline says the restore stopped"), GetHeadline(RollingBack).Contains(TEXT("back from the backup stopped")));
	TestTrue(TEXT("the project state names the parked files"), GetProjectState(RollingBack).Contains(TEXT("rollback/Previous")));
	FAssetMoverReport RolledBack = RollingBack;
	RolledBack.Status = TEXT("rolled_back");
	RolledBack.Stages.Last().Status = TEXT("done");
	TestFalse(TEXT("a finished rollback can't be restored again"), CanRestore(RolledBack));
	TestTrue(TEXT("a finished rollback has no project state"), GetProjectState(RolledBack).IsEmpty());
	TestEqual(TEXT("status label"), GetStatusLabel(TEXT("rolled_back")), FString(TEXT("Restored from backup")));

	// A Move stopped before it began, with a skipped clear and a rollback stopped before it began, changed nothing.
	{
		FAssetMoverReport NeverMoved = Stopped;
		NeverMoved.Stages.Reset();
		for (const TCHAR* Name : { TEXT("ClearDestination"), TEXT("Move"), TEXT("Rollback") })
		{
			FAssetMoverStage& Stage = NeverMoved.Stages.AddDefaulted_GetRef();
			Stage.Name = Name;
			Stage.Status = FCString::Strcmp(Name, TEXT("ClearDestination")) == 0 ? TEXT("skipped") : TEXT("stopped");
			Stage.Detail = FCString::Strcmp(Name, TEXT("ClearDestination")) == 0 ? FString() : FString(AssetMover::StoppedBeforeStartDetail);
		}
		TestFalse(TEXT("a rollback stopped before it began is not a rollback"), IsRollback(NeverMoved));
		TestTrue(TEXT("the project state says nothing was moved"), GetProjectState(NeverMoved).Contains(TEXT("Nothing was moved yet")));
		FString WhyNot;
		CanRestore(NeverMoved, &WhyNot);
		TestTrue(TEXT("restore says there is nothing to put back"), WhyNot.Contains(TEXT("nothing to put back")));
	}

	TestEqual(TEXT("stage label"), GetStageLabel(TEXT("RehomeActors")), FString(TEXT("Update actor files")));
	TestEqual(TEXT("bytes"), FormatBytes(6871947674ll), FString(TEXT("6.4 GB")));

	// Summary map count must exclude maps whose resave was put back, and verify crashes are reported separately.
	FAssetMoverReport MapSummary;
	MapSummary.Status = TEXT("succeeded_with_warnings");
	MapSummary.Job.Source = TEXT("/Game/Castle");
	MapSummary.Job.Destination = TEXT("/Game/ThirdParty/Castle");
	MapSummary.PackagesResaved = 5;
	FAssetMoverMapResult RestoredMap;
	RestoredMap.PackageName = TEXT("/Game/ThirdParty/Castle/Maps/Demo");
	RestoredMap.bRestored = true;
	MapSummary.Maps.Add(RestoredMap);
	MapSummary.VerifyCrashedPackages.Add(TEXT("/Game/ThirdParty/Castle/BP_Crash"));
	TestTrue(TEXT("restored map is not counted as resaved"), GetResultSummary(MapSummary).Contains(TEXT("0 maps resaved (1 put back)")));
	const TArray<FFinding> MapFindings = DescribeFindings(MapSummary);
	const FFinding* VerifyCrash = MapFindings.FindByPredicate([](const FFinding& Finding) { return Finding.Title.Contains(TEXT("crashed verification")); });
	if (TestNotNull(TEXT("verify crash gets its own finding"), VerifyCrash))
	{
		TestTrue(TEXT("verify crash does not claim it was restored from backup"), !VerifyCrash->Detail.Contains(TEXT("backup")));
		TestTrue(TEXT("verify crash says load was not confirmed"), VerifyCrash->Detail.Contains(TEXT("not confirmed")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverSafetyHelpersTest,
	"AssetMover.Safety.Helpers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverSafetyHelpersTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString Root = FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / MakeJobId();
	ON_SCOPE_EXIT { Files.DeleteDirectory(*Root, false, true); };

	// Empty destination directory still counts as existing (matches Preflight).
	const FString EmptyDest = Root / TEXT("EmptyDest");
	const FString AbsentA = Root / TEXT("AbsentA");
	const FString AbsentB = Root / TEXT("AbsentB");
	TestTrue(TEXT("created empty dest"), Files.MakeDirectory(*EmptyDest, true));
	TestTrue(TEXT("empty directory counts as existing destination"), DoesDestinationExist(EmptyDest, AbsentA, AbsentB));
	TestFalse(TEXT("all absent does not exist"), DoesDestinationExist(AbsentA, AbsentA, AbsentB));

	// CleanupDirectoryMoveArtifacts only removes staging artifacts when a matching publish marker proves ownership.
	const FString From = Root / TEXT("From");
	const FString To = Root / TEXT("To");
	TestTrue(TEXT("created unrelated retired dir"), Files.MakeDirectory(*(From + TEXT(".assetmover-retired")), true));
	FString Error;
	TestTrue(TEXT("cleanup without marker succeeds as no-op"), CleanupDirectoryMoveArtifacts(From, To, Error));
	TestTrue(TEXT("unrelated retired dir is preserved without publish marker"), Files.DirectoryExists(*(From + TEXT(".assetmover-retired"))));

	TestTrue(TEXT("created staged copy"), Files.MakeDirectory(*(To + TEXT(".assetmover-copy")), true));
	TestTrue(TEXT("wrote publish marker"), WriteTextAtomically(To + TEXT(".assetmover-publish"), From));
	TestTrue(TEXT("cleanup removes owned staging artifacts"), CleanupDirectoryMoveArtifacts(From, To, Error));
	TestFalse(TEXT("staged copy removed"), Files.DirectoryExists(*(To + TEXT(".assetmover-copy"))));
	TestFalse(TEXT("retired dir removed"), Files.DirectoryExists(*(From + TEXT(".assetmover-retired"))));
	TestFalse(TEXT("publish marker removed"), Files.FileExists(*(To + TEXT(".assetmover-publish"))));

	// HaveIdenticalSubsetFiles accepts partial deletes while rejecting modified or newly added files.
	const FString BackupCopy = Root / TEXT("BackupCopy");
	const FString LiveDest = Root / TEXT("LiveDest");
	TestTrue(TEXT("created backup files"), FFileHelper::SaveStringToFile(TEXT("aaa"), *(BackupCopy / TEXT("A.bin")))
		&& FFileHelper::SaveStringToFile(TEXT("bbb"), *(BackupCopy / TEXT("B.bin"))));
	TestTrue(TEXT("created partial live file"), FFileHelper::SaveStringToFile(TEXT("aaa"), *(LiveDest / TEXT("A.bin"))));
	TestTrue(TEXT("added .DS_Store in live destination"), FFileHelper::SaveStringToFile(TEXT("finder"), *(LiveDest / TEXT(".DS_Store"))));
	TestTrue(TEXT("partial delete subset matches backup despite .DS_Store"), HaveIdenticalSubsetFiles(LiveDest, BackupCopy));
	Files.Delete(*(LiveDest / TEXT(".DS_Store")), false, true, true);
	TestTrue(TEXT("added new file in destination"), FFileHelper::SaveStringToFile(TEXT("new"), *(LiveDest / TEXT("New.bin"))));
	TestFalse(TEXT("added file is rejected by subset check"), HaveIdenticalSubsetFiles(LiveDest, BackupCopy));
	Files.Delete(*(LiveDest / TEXT("New.bin")), false, true, true);
	TestTrue(TEXT("modified existing file in destination"), FFileHelper::SaveStringToFile(TEXT("zzz"), *(LiveDest / TEXT("A.bin"))));
	TestFalse(TEXT("modified file is rejected by subset check"), HaveIdenticalSubsetFiles(LiveDest, BackupCopy));
#if PLATFORM_UNIX || PLATFORM_MAC
	TestTrue(TEXT("restored matching live file"), FFileHelper::SaveStringToFile(TEXT("aaa"), *(LiveDest / TEXT("A.bin"))));
	const FString UnreadableSub = LiveDest / TEXT("UnreadableSub");
	TestTrue(TEXT("created matching nested backup and live files"),
		FFileHelper::SaveStringToFile(TEXT("sub"), *(BackupCopy / TEXT("UnreadableSub/S.bin")))
		&& FFileHelper::SaveStringToFile(TEXT("sub"), *(UnreadableSub / TEXT("S.bin"))));
	TestTrue(TEXT("readable nested subset matches"), HaveIdenticalSubsetFiles(LiveDest, BackupCopy));
	chmod(TCHAR_TO_UTF8(*UnreadableSub), 0000);
	ON_SCOPE_EXIT { chmod(TCHAR_TO_UTF8(*UnreadableSub), 0755); };
	if (geteuid() != 0)
	{
		TestFalse(TEXT("unreadable subdirectory in subset fails closed"), HaveIdenticalSubsetFiles(LiveDest, BackupCopy));
	}
	chmod(TCHAR_TO_UTF8(*UnreadableSub), 0755);
#endif

	// HaveIdenticalFiles ignores OS metadata files such as .DS_Store, Thumbs.db, and AppleDouble files.
	const FString IdentA = Root / TEXT("IdentA");
	const FString IdentB = Root / TEXT("IdentB");
	TestTrue(TEXT("wrote identical base files"), FFileHelper::SaveStringToFile(TEXT("mesh-bytes"), *(IdentA / TEXT("Mesh.uasset")))
		&& FFileHelper::SaveStringToFile(TEXT("mesh-bytes"), *(IdentB / TEXT("Mesh.uasset"))));
	TestTrue(TEXT("wrote OS metadata into IdentA and IdentB"), FFileHelper::SaveStringToFile(TEXT("finder"), *(IdentA / TEXT(".DS_Store")))
		&& FFileHelper::SaveStringToFile(TEXT("ad"), *(IdentB / TEXT("._Mesh.uasset")))
		&& FFileHelper::SaveStringToFile(TEXT("win"), *(IdentB / TEXT("Thumbs.db"))));
	TestTrue(TEXT("HaveIdenticalFiles ignores OS metadata files"), HaveIdenticalFiles(IdentA, IdentB));
	TestFalse(TEXT("missing directories are not identical empty copies"), HaveIdenticalFiles(Root / TEXT("MissingA"), Root / TEXT("MissingB")));

	// DeleteDirectoryNoFollow removes regular directory trees and never descends into symlinked directories.
	const FString PlainDeleteDir = Root / TEXT("PlainDeleteDir");
	TestTrue(TEXT("created nested file for DeleteDirectoryNoFollow"), FFileHelper::SaveStringToFile(TEXT("nested"), *(PlainDeleteDir / TEXT("Sub/File.uasset"))));
	TestTrue(TEXT("DeleteDirectoryNoFollow removes plain directory tree"), DeleteDirectoryNoFollow(PlainDeleteDir, Error));
	TestFalse(TEXT("plain directory tree removed"), Files.DirectoryExists(*PlainDeleteDir));

	// CanWriteFile accepts writable folders and rejects read-only files.
	const FString WritableFile = Root / TEXT("test.ini");
	TestTrue(TEXT("writable directory passes CanWriteFile"), CanWriteFile(WritableFile, Error));
	TestTrue(TEXT("created test file"), WriteTextAtomically(WritableFile, TEXT("[CoreRedirects]\n")));
	TestTrue(TEXT("writable existing file passes CanWriteFile"), CanWriteFile(WritableFile, Error));
	TestTrue(TEXT("marked test file read-only"), FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*WritableFile, true));
	ON_SCOPE_EXIT { FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*WritableFile, false); };
	TestFalse(TEXT("read-only file fails CanWriteFile"), CanWriteFile(WritableFile, Error));

	// Backup project-ownership check rejects both foreign ProjectFile and backups outside the project's backup root.
	FAssetMoverReport ForeignReport;
	ForeignReport.ProjectFile = Root / TEXT("OtherProject/OtherProject.uproject");
	ForeignReport.BackupDir = Root / TEXT("OtherProject/Saved/AssetMover/Backups/job1");
	FString OwnershipReason;
	TestFalse(TEXT("backup from another project is rejected"), IsBackupOwnedByCurrentProject(ForeignReport, OwnershipReason));
	TestFalse(TEXT("rejection explains why"), OwnershipReason.IsEmpty());

	FAssetMoverReport OutsideRootReport;
	OutsideRootReport.ProjectFile = GetProjectFileFull();
	OutsideRootReport.BackupDir = Root / TEXT("OutsideBackupRoot");
	TestFalse(TEXT("backup outside configured backup root is rejected even if ProjectFile matches"),
		IsBackupOwnedByCurrentProject(OutsideRootReport, OwnershipReason));

	FAssetMoverReport LegacyExternalReport;
	LegacyExternalReport.BackupDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("../SharedBackups/job-legacy"));
	TestFalse(TEXT("legacy report without ProjectFile outside project dir is rejected"),
		IsBackupOwnedByCurrentProject(LegacyExternalReport, OwnershipReason));

	FAssetMoverReport LegacyInternalReport;
	LegacyInternalReport.BackupDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups/job-legacy"));
	TestTrue(TEXT("legacy report without ProjectFile inside project dir is accepted"),
		IsBackupOwnedByCurrentProject(LegacyInternalReport, OwnershipReason));

	FAssetMoverReport OwnReport;
	OwnReport.ProjectFile = GetProjectFileFull();
	OwnReport.BackupDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups/job-own"));
	TestTrue(TEXT("backup under current project backup root is accepted"), IsBackupOwnedByCurrentProject(OwnReport, OwnershipReason));

	// The Backups root directory itself must never be accepted as a deletable job backup.
	FAssetMoverReport RootSelfReport;
	RootSelfReport.ProjectFile = GetProjectFileFull();
	RootSelfReport.BackupDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups"));
	TestFalse(TEXT("Backups root itself is rejected by ownership check"), IsBackupOwnedByCurrentProject(RootSelfReport, OwnershipReason));

	FAssetMoverReport LegacyRootSelfReport;
	LegacyRootSelfReport.BackupDir = RootSelfReport.BackupDir;
	TestFalse(TEXT("legacy Backups root itself is rejected by ownership check"), IsBackupOwnedByCurrentProject(LegacyRootSelfReport, OwnershipReason));

#if PLATFORM_UNIX || PLATFORM_MAC
	// A symlink inside Saved/AssetMover/Backups pointing outside the project must be rejected (both directly and for a child path).
	const FString ExternalTarget = FPaths::ConvertRelativePathToFull(Root / TEXT("ExternalForeignBackup"));
	TestTrue(TEXT("created external backup dir"), Files.MakeDirectory(*ExternalTarget, true));
	const FString SymlinkInBackups = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups")) / (TEXT("_am_symlink_") + MakeJobId());
	Files.MakeDirectory(*FPaths::GetPath(SymlinkInBackups), true);
	if (symlink(TCHAR_TO_UTF8(*ExternalTarget), TCHAR_TO_UTF8(*SymlinkInBackups)) == 0)
	{
		ON_SCOPE_EXIT { unlink(TCHAR_TO_UTF8(*SymlinkInBackups)); };
		FAssetMoverReport SymlinkLegacyReport;
		SymlinkLegacyReport.BackupDir = SymlinkInBackups;
		TestFalse(TEXT("symlink inside Backups pointing outside project is rejected"),
			IsBackupOwnedByCurrentProject(SymlinkLegacyReport, OwnershipReason));
		SymlinkLegacyReport.BackupDir = SymlinkInBackups / TEXT("nonexistent-child-job");
		TestFalse(TEXT("child under symlink escaping Backups is also rejected"),
			IsBackupOwnedByCurrentProject(SymlinkLegacyReport, OwnershipReason));
	}

	// DeleteDirectoryNoFollow must remove a directory and its symlink without touching the symlink's external target or sentinel file.
	const FString ExternalSentinelDir = FPaths::ConvertRelativePathToFull(Root / TEXT("ExternalSentinelDir"));
	const FString SentinelFile = ExternalSentinelDir / TEXT("Sentinel.uasset");
	TestTrue(TEXT("created external sentinel file"), FFileHelper::SaveStringToFile(TEXT("do-not-delete"), *SentinelFile));
	const FString DirWithSymlink = FPaths::ConvertRelativePathToFull(Root / TEXT("DirWithSymlink"));
	TestTrue(TEXT("created real file inside DirWithSymlink"), FFileHelper::SaveStringToFile(TEXT("delete-me"), *(DirWithSymlink / TEXT("Real.uasset"))));
	const FString ChildSymlink = DirWithSymlink / TEXT("LinkedExternal");
	const FString TopLevelSymlink = FPaths::ConvertRelativePathToFull(Root / TEXT("TopLevelSymlink"));
	ON_SCOPE_EXIT
	{
		unlink(TCHAR_TO_UTF8(*ChildSymlink));
		unlink(TCHAR_TO_UTF8(*TopLevelSymlink));
	};
	if (TestEqual(TEXT("created symlink to external dir"), symlink(TCHAR_TO_UTF8(*ExternalSentinelDir), TCHAR_TO_UTF8(*ChildSymlink)), 0))
	{
		TestTrue(TEXT("DeleteDirectoryNoFollow removes directory containing symlink"), DeleteDirectoryNoFollow(DirWithSymlink, Error));
		struct stat LinkStat;
		TestTrue(TEXT("child symlink removed"), lstat(TCHAR_TO_UTF8(*ChildSymlink), &LinkStat) != 0);
		TestFalse(TEXT("DirWithSymlink removed"), Files.DirectoryExists(*DirWithSymlink));
		TestTrue(TEXT("external target directory untouched"), Files.DirectoryExists(*ExternalSentinelDir));
		TestTrue(TEXT("external sentinel file untouched"), Files.FileExists(*SentinelFile));
	}
	if (TestEqual(TEXT("created top-level symlink to external dir"), symlink(TCHAR_TO_UTF8(*ExternalSentinelDir), TCHAR_TO_UTF8(*TopLevelSymlink)), 0))
	{
		TestTrue(TEXT("DeleteDirectoryNoFollow unlinks top-level symlink without descending"), DeleteDirectoryNoFollow(TopLevelSymlink, Error));
		struct stat TopStat;
		TestTrue(TEXT("top-level symlink removed"), lstat(TCHAR_TO_UTF8(*TopLevelSymlink), &TopStat) != 0);
		TestTrue(TEXT("external target directory still untouched"), Files.DirectoryExists(*ExternalSentinelDir));
		TestTrue(TEXT("external sentinel file still untouched"), Files.FileExists(*SentinelFile));
	}

	// DeleteDirectory itself (not just DeleteDirectoryNoFollow) must also never follow directory symlinks.
	const FString PlainDirWithSymlink = FPaths::ConvertRelativePathToFull(Root / TEXT("PlainDirWithSymlink"));
	TestTrue(TEXT("created real file inside PlainDirWithSymlink"), FFileHelper::SaveStringToFile(TEXT("delete-me-too"), *(PlainDirWithSymlink / TEXT("Real.uasset"))));
	const FString PlainChildSymlink = PlainDirWithSymlink / TEXT("LinkedExternal");
	const FString PlainTopSymlink = FPaths::ConvertRelativePathToFull(Root / TEXT("PlainTopSymlink"));
	ON_SCOPE_EXIT
	{
		unlink(TCHAR_TO_UTF8(*PlainChildSymlink));
		unlink(TCHAR_TO_UTF8(*PlainTopSymlink));
	};
	if (TestEqual(TEXT("created symlink inside PlainDirWithSymlink"), symlink(TCHAR_TO_UTF8(*ExternalSentinelDir), TCHAR_TO_UTF8(*PlainChildSymlink)), 0))
	{
		TestTrue(TEXT("DeleteDirectory removes directory containing symlink without following"), DeleteDirectory(PlainDirWithSymlink, Error));
		struct stat LinkStat;
		TestTrue(TEXT("DeleteDirectory removed child symlink"), lstat(TCHAR_TO_UTF8(*PlainChildSymlink), &LinkStat) != 0);
		TestFalse(TEXT("PlainDirWithSymlink removed"), Files.DirectoryExists(*PlainDirWithSymlink));
		TestTrue(TEXT("external target directory untouched by DeleteDirectory"), Files.DirectoryExists(*ExternalSentinelDir));
		TestTrue(TEXT("external sentinel file untouched by DeleteDirectory"), Files.FileExists(*SentinelFile));
	}
	if (TestEqual(TEXT("created top-level symlink for DeleteDirectory"), symlink(TCHAR_TO_UTF8(*ExternalSentinelDir), TCHAR_TO_UTF8(*PlainTopSymlink)), 0))
	{
		TestTrue(TEXT("DeleteDirectory unlinks top-level symlink without descending"), DeleteDirectory(PlainTopSymlink, Error));
		struct stat TopStat;
		TestTrue(TEXT("DeleteDirectory removed top-level symlink"), lstat(TCHAR_TO_UTF8(*PlainTopSymlink), &TopStat) != 0);
		TestTrue(TEXT("external target directory still untouched by DeleteDirectory"), Files.DirectoryExists(*ExternalSentinelDir));
		TestTrue(TEXT("external sentinel file still untouched by DeleteDirectory"), Files.FileExists(*SentinelFile));
	}
#endif

	// IsDirectoryInsideMountContent accepts real folders strictly inside Content/ and rejects the mount root or folders under escaping symlinks.
	FString NormalMountFolder;
	if (TestTrue(TEXT("mapped normal /Game folder"), ContentPathToDirectory(TEXT("/Game/_AMMountCheck_") + MakeJobId(), NormalMountFolder)))
	{
		TestTrue(TEXT("normal /Game folder is inside mount content"),
			IsDirectoryInsideMountContent(TEXT("/Game/_AMMountCheck"), NormalMountFolder, Error));
	}
	FString ContentMountDir;
	if (TestTrue(TEXT("mapped /Game root"), ContentPathToDirectory(TEXT("/Game"), ContentMountDir)))
	{
		TestFalse(TEXT("mount root itself is rejected by IsDirectoryInsideMountContent"),
			IsDirectoryInsideMountContent(TEXT("/Game/Pack"), ContentMountDir, Error));
	}
#if PLATFORM_UNIX || PLATFORM_MAC
	const FString ExternalMountEscape = FPaths::ConvertRelativePathToFull(Root / TEXT("ExternalForeignContent"));
	TestTrue(TEXT("created external foreign pack folder"), Files.MakeDirectory(*(ExternalMountEscape / TEXT("Pack")), true));
	const FString SymlinkParentRel = TEXT("_AMSymlinkMount_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
	const FString SymlinkParentContent = TEXT("/Game/") + SymlinkParentRel;
	FString SymlinkParentDir, EscapingChildDir;
	if (TestTrue(TEXT("mapped symlink parent in Content"), ContentPathToDirectory(SymlinkParentContent, SymlinkParentDir))
		&& TestTrue(TEXT("mapped child under symlink parent"), ContentPathToDirectory(SymlinkParentContent + TEXT("/Pack"), EscapingChildDir)))
	{
		Files.MakeDirectory(*FPaths::GetPath(SymlinkParentDir), true);
		ON_SCOPE_EXIT { unlink(TCHAR_TO_UTF8(*SymlinkParentDir)); };
		if (TestEqual(TEXT("created symlink parent in Content pointing outside Content/"),
			symlink(TCHAR_TO_UTF8(*ExternalMountEscape), TCHAR_TO_UTF8(*SymlinkParentDir)), 0))
		{
			TestFalse(TEXT("existing folder under symlinked parent pointing outside Content/ is rejected"),
				IsDirectoryInsideMountContent(SymlinkParentContent + TEXT("/Pack"), EscapingChildDir, Error));
			TestFalse(TEXT("non-existent folder under symlinked parent pointing outside Content/ is rejected"),
				IsDirectoryInsideMountContent(SymlinkParentContent + TEXT("/NewPack"), SymlinkParentDir / TEXT("NewPack"), Error));
			TestFalse(TEXT("symlinked directory itself in Content/ is rejected"),
				IsDirectoryInsideMountContent(SymlinkParentContent, SymlinkParentDir, Error));
			unlink(TCHAR_TO_UTF8(*SymlinkParentDir));
		}
	}

	const FString RealInMountRel = TEXT("_AMRealMount_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
	const FString AliasInMountRel = TEXT("_AMAliasMount_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
	const FString RealInMountContent = TEXT("/Game/") + RealInMountRel;
	const FString AliasInMountContent = TEXT("/Game/") + AliasInMountRel;
	FString RealInMountDir, AliasInMountDir;
	if (TestTrue(TEXT("mapped real folder in Content"), ContentPathToDirectory(RealInMountContent, RealInMountDir))
		&& TestTrue(TEXT("mapped alias folder in Content"), ContentPathToDirectory(AliasInMountContent, AliasInMountDir)))
	{
		ON_SCOPE_EXIT
		{
			unlink(TCHAR_TO_UTF8(*AliasInMountDir));
			Files.DeleteDirectory(*RealInMountDir, false, true);
		};
		TestTrue(TEXT("created real folder in Content"), Files.MakeDirectory(*(RealInMountDir / TEXT("Pack")), true));
		if (TestEqual(TEXT("created in-mount symlink alias Content/Alias -> Content/Real"),
			symlink(TCHAR_TO_UTF8(*RealInMountDir), TCHAR_TO_UTF8(*AliasInMountDir)), 0))
		{
			TestFalse(TEXT("in-mount symlink alias itself is rejected"),
				IsDirectoryInsideMountContent(AliasInMountContent, AliasInMountDir, Error));
			TestFalse(TEXT("existing child under in-mount symlink alias is rejected"),
				IsDirectoryInsideMountContent(AliasInMountContent + TEXT("/Pack"), AliasInMountDir / TEXT("Pack"), Error));
			TestFalse(TEXT("non-existent child under in-mount symlink alias is rejected"),
				IsDirectoryInsideMountContent(AliasInMountContent + TEXT("/NewPack"), AliasInMountDir / TEXT("NewPack"), Error));
		}
	}
#endif

	// Quarantine journals manifest atomically and restores cleanly.
	const FString OrphanDir = Root / TEXT("OrphanFolder");
	TestTrue(TEXT("created orphan folder"), Files.MakeDirectory(*OrphanDir, true));
	TestTrue(TEXT("created orphan file"), FFileHelper::SaveStringToFile(TEXT("actor"), *(OrphanDir / TEXT("A.uasset"))));
	FString QuarantineDir;
	TestTrue(TEXT("quarantine succeeds"), QuarantineDirectories({ OrphanDir }, TEXT("Unit test"), QuarantineDir, Error));
	ON_SCOPE_EXIT { if (!QuarantineDir.IsEmpty()) { Files.DeleteDirectory(*QuarantineDir, false, true); } };
	TestTrue(TEXT("manifest written"), Files.FileExists(*(QuarantineDir / TEXT("manifest.txt"))));
	TestFalse(TEXT("original orphan folder moved"), Files.DirectoryExists(*OrphanDir));
	const TArray<FQuarantineEntry> Quarantines = ListQuarantines();
	const FQuarantineEntry* Found = Quarantines.FindByPredicate([&QuarantineDir](const FQuarantineEntry& Entry)
	{
		return FPaths::IsSamePath(Entry.Directory, QuarantineDir);
	});
	if (TestNotNull(TEXT("quarantine listed with manifest"), Found))
	{
		TestEqual(TEXT("one quarantined folder"), Found->Folders.Num(), 1);
		int32 RestoredCount = 0;
		TestTrue(TEXT("restore puts folder back"), RestoreQuarantine(*Found, RestoredCount, Error));
		TestEqual(TEXT("restored one folder"), RestoredCount, 1);
		TestTrue(TEXT("orphan file is back"), Files.FileExists(*(OrphanDir / TEXT("A.uasset"))));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverBackupManifestTest,
	"AssetMover.Recovery.BackupManifest",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverBackupManifestTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString Root = FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / MakeJobId();
	ON_SCOPE_EXIT { Files.DeleteDirectory(*Root, false, true); };

	const FString SourceFile = Root / TEXT("Source/AssetA.bin");
	const FString ActorFile = Root / TEXT("ExternalActors/Map/Actor1.bin");
	TestTrue(TEXT("wrote source file"), FFileHelper::SaveStringToFile(TEXT("original-asset-bytes"), *SourceFile));
	TestTrue(TEXT("wrote actor file"), FFileHelper::SaveStringToFile(TEXT("actor-bytes"), *ActorFile));

	FAssetMoverBackupManifest Manifest;
	FString Error;
	TestTrue(TEXT("built backup manifest"), BuildBackupManifest(Root, { TEXT("Source"), TEXT("ExternalActors") }, Manifest, Error));
	TestEqual(TEXT("manifest recorded both files"), Manifest.Files.Num(), 2);
	TestTrue(TEXT("intact backup passes verification"), VerifyBackupManifest(Root, Manifest, Error));

	// OS metadata files added later (e.g. inspecting the backup in Finder/Explorer) must not block rollback.
	TestTrue(TEXT("wrote .DS_Store"), FFileHelper::SaveStringToFile(TEXT("mac"), *(Root / TEXT("Source/.DS_Store"))));
	TestTrue(TEXT("wrote Thumbs.db"), FFileHelper::SaveStringToFile(TEXT("win"), *(Root / TEXT("Source/Thumbs.db"))));
	TestTrue(TEXT("wrote AppleDouble"), FFileHelper::SaveStringToFile(TEXT("ad"), *(Root / TEXT("Source/._AssetA.bin"))));
	TestTrue(TEXT("OS metadata files are ignored by manifest verification"), VerifyBackupManifest(Root, Manifest, Error));

#if PLATFORM_UNIX || PLATFORM_MAC
	// Replacing a backed-up file with a symlink pointing to an external file with identical content must fail verification.
	{
		const FString ExternalDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / (MakeJobId() + TEXT("-ext")));
		ON_SCOPE_EXIT { Files.DeleteDirectory(*ExternalDir, false, true); };
		const FString ExternalIdenticalFile = ExternalDir / TEXT("IdenticalAssetA.bin");
		const FString FullSourceFile = FPaths::ConvertRelativePathToFull(SourceFile);
		TestTrue(TEXT("wrote external file with identical content"), FFileHelper::SaveStringToFile(TEXT("original-asset-bytes"), *ExternalIdenticalFile));
		TestTrue(TEXT("removed real backed-up file before symlink swap"), Files.Delete(*FullSourceFile, false, true, true));
		{
			ON_SCOPE_EXIT { unlink(TCHAR_TO_UTF8(*FullSourceFile)); };
			if (TestEqual(TEXT("created symlink in backup pointing to external identical file"),
				symlink(TCHAR_TO_UTF8(*ExternalIdenticalFile), TCHAR_TO_UTF8(*FullSourceFile)), 0))
			{
				TestFalse(TEXT("symlinked backed-up file with identical content fails VerifyBackupManifest"),
					VerifyBackupManifest(Root, Manifest, Error));
				TestTrue(TEXT("VerifyBackupManifest reports Backup verification failed prefix"),
					Error.StartsWith(TEXT("Backup verification failed:")));
			}
		}
		TestTrue(TEXT("restored real backed-up file after symlink check"), FFileHelper::SaveStringToFile(TEXT("original-asset-bytes"), *SourceFile));
		TestTrue(TEXT("intact backup passes verification after restoring real file"), VerifyBackupManifest(Root, Manifest, Error));
	}
#endif

	// Extra unverified non-metadata file under Source/ must be rejected so rollback never publishes unverified content.
	const FString ExtraAsset = Root / TEXT("Source/UnverifiedExtra.uasset");
	TestTrue(TEXT("wrote extra unverified file"), FFileHelper::SaveStringToFile(TEXT("stray"), *ExtraAsset));
	TestFalse(TEXT("extra unverified file fails manifest verification"), VerifyBackupManifest(Root, Manifest, Error));
	Files.Delete(*ExtraAsset, false, true, true);

	// Unrecorded restore subdirectory must be rejected when AllowedSubdirs is supplied.
	const TArray<FString> AllowedSubdirs = { TEXT("Source"), TEXT("ExternalActors") };
	TestTrue(TEXT("created unrecorded Replaced/ExternalActors"), Files.MakeDirectory(*(Root / TEXT("Replaced/ExternalActors")), true));
	TestFalse(TEXT("unrecorded restore subdir fails manifest verification"), VerifyBackupManifest(Root, Manifest, Error, &AllowedSubdirs));
	Files.DeleteDirectory(*(Root / TEXT("Replaced")), false, true);

	// Modifying 1 byte without changing file count or total bytes must fail.
	TestTrue(TEXT("corrupted 1 byte in source file"), FFileHelper::SaveStringToFile(TEXT("original-asset-byteX"), *SourceFile));
	TestFalse(TEXT("hash mismatch fails manifest verification"), VerifyBackupManifest(Root, Manifest, Error));

	// Deleting a backed-up file and adding a larger unrelated file must still fail.
	Files.Delete(*SourceFile, false, true, true);
	TestTrue(TEXT("added larger replacement file"), FFileHelper::SaveStringToFile(TEXT("much-larger-unrelated-file-contents"), *(Root / TEXT("Source/Other.bin"))));
	TestFalse(TEXT("missing recorded file fails even when total files and bytes are larger"), VerifyBackupManifest(Root, Manifest, Error));

	// Empty manifest, manifest without Source/ files, and path-traversal entries must all be rejected.
	FAssetMoverBackupManifest EmptyManifest;
	TestFalse(TEXT("empty manifest is rejected"), VerifyBackupManifest(Root, EmptyManifest, Error));

	FAssetMoverBackupManifest NoSourceManifest;
	NoSourceManifest.Files.Add(Manifest.Files.Last()); // ExternalActors only
	TestFalse(TEXT("manifest without Source/ entry is rejected"), VerifyBackupManifest(Root, NoSourceManifest, Error));

	FAssetMoverBackupManifest TraversalManifest;
	FAssetMoverBackupFile BadEntry;
	BadEntry.RelativePath = TEXT("../escape.bin");
	BadEntry.Size = 1;
	BadEntry.Hash = TEXT("00000000000000000000000000000000");
	TraversalManifest.Files.Add(BadEntry);
	TestFalse(TEXT("path-traversal manifest entry is rejected"), VerifyBackupManifest(Root, TraversalManifest, Error));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverClearDestinationGuardTest,
	"AssetMover.Recovery.ClearDestinationGuard",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverClearDestinationGuardTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	const FScopedDefaultEngineIni KeepDefaultEngineIni;
	IFileManager& Files = IFileManager::Get();
	const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
	const FString SourcePath = TEXT("/Game/_AMTestSrc_") + Tag;
	const FString DestPath = TEXT("/Game/_AMTestDst_") + Tag;
	FString SourceDir, DestDir;
	if (!TestTrue(TEXT("mapped source dir"), ContentPathToDirectory(SourcePath, SourceDir))
		|| !TestTrue(TEXT("mapped dest dir"), ContentPathToDirectory(DestPath, DestDir)))
	{
		return false;
	}
	const FString JobId = MakeJobId();
	const FString JobDir = GetJobDirectory(JobId);
	const FString BackupDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups")) / JobId;
	ON_SCOPE_EXIT
	{
		Files.Delete(*DestDir, false, true, true);
		Files.DeleteDirectory(*SourceDir, false, true);
		Files.DeleteDirectory(*DestDir, false, true);
		Files.DeleteDirectory(*JobDir, false, true);
		Files.DeleteDirectory(*BackupDir, false, true);
	};

	// Seed a job stopped right after Backup with bReplaceExisting = true.
	TestTrue(TEXT("wrote source file"), FFileHelper::SaveStringToFile(TEXT("src"), *(SourceDir / TEXT("New.bin"))));
	TestTrue(TEXT("wrote dest A"), FFileHelper::SaveStringToFile(TEXT("dest-a"), *(DestDir / TEXT("A.bin"))));
	TestTrue(TEXT("wrote dest B"), FFileHelper::SaveStringToFile(TEXT("dest-b"), *(DestDir / TEXT("B.bin"))));
	FString Error;
	TestTrue(TEXT("copied source backup"), CopyDirectory(SourceDir, BackupDir / TEXT("Source"), Error));
	TestTrue(TEXT("copied replaced backup"), CopyDirectory(DestDir, BackupDir / TEXT("Replaced/Content"), Error));

	FAssetMoverJob Job;
	Job.JobId = JobId;
	Job.Source = SourcePath;
	Job.Destination = DestPath;
	Job.bReplaceExisting = true;
	Job.bBackup = true;

	FAssetMoverInventory Inventory;
	Inventory.ContentFiles = 1;
	FAssetMoverPackage DummyPkg;
	DummyPkg.PackageName = SourcePath + TEXT("/New");
	Inventory.Packages.Add(DummyPkg);
	TestTrue(TEXT("saved inventory"), SaveJson(Inventory, JobDir / TEXT("inventory.json")));

	auto WriteStoppedAfterBackup = [&]()
	{
		FAssetMoverReport Report;
		Report.Job = Job;
		Report.ProjectFile = GetProjectFileFull();
		Report.Status = TEXT("stopped");
		Report.BackupDir = BackupDir;
		Report.BackedUpSubdirs = { TEXT("Source"), TEXT("Replaced/Content") };
		FAssetMoverStage BackupStage;
		BackupStage.Name = TEXT("Backup");
		BackupStage.Status = TEXT("done");
		Report.Stages.Add(BackupStage);
		return SaveJson(Report, JobDir / TEXT("report.json"));
	};

	// 1. Adding a new file to Destination after Backup must block ClearDestination and preserve the file.
	AddExpectedError(TEXT("contains files that were added or changed since the backup was taken"), EAutomationExpectedErrorFlags::Contains, 4);
	AddExpectedError(TEXT("Backup verification failed: backup file"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("is a file, not a folder."), EAutomationExpectedErrorFlags::Contains, 4);
	AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 6);
	TestTrue(TEXT("wrote report"), WriteStoppedAfterBackup());
	TestTrue(TEXT("added newer file at destination"), FFileHelper::SaveStringToFile(TEXT("user-edit"), *(DestDir / TEXT("NewerUserFile.bin"))));
	FAssetMoverRunOptions Options;
	Options.bIgnoreRunningEditors = true;
	{
		FAssetMoverPipeline Pipeline(Job, Options);
		TestEqual(TEXT("resume blocks when destination gained a new file"), Pipeline.Run(), 1);
		TestTrue(TEXT("newer user file survived"), Files.FileExists(*(DestDir / TEXT("NewerUserFile.bin"))));
	}
	Files.Delete(*(DestDir / TEXT("NewerUserFile.bin")), false, true, true);

	// 2. Modifying an existing destination file (same length) must also block ClearDestination.
	TestTrue(TEXT("rewrote report"), WriteStoppedAfterBackup());
	TestTrue(TEXT("modified dest A"), FFileHelper::SaveStringToFile(TEXT("dest-X"), *(DestDir / TEXT("A.bin"))));
	{
		FAssetMoverPipeline Pipeline(Job, Options);
		TestEqual(TEXT("resume blocks when destination file was modified"), Pipeline.Run(), 1);
		FString Kept;
		TestTrue(TEXT("modified file survived"), FFileHelper::LoadFileToString(Kept, *(DestDir / TEXT("A.bin"))) && Kept == TEXT("dest-X"));
	}

	// 3. Restoring A.bin and deleting B.bin (simulating an interrupted partial delete) must allow ClearDestination to finish.
	TestTrue(TEXT("restored A.bin"), FFileHelper::SaveStringToFile(TEXT("dest-a"), *(DestDir / TEXT("A.bin"))));
	Files.Delete(*(DestDir / TEXT("B.bin")), false, true, true);
	TestTrue(TEXT("rewrote report for partial delete"), WriteStoppedAfterBackup());
	// Mark Move/Redirect/Resave/Verify skipped/done? Better: let Move fail or stop? Just check ClearDestination stage status after running!
	{
		// Pre-create a conflicting redirect or let it stop at Move? Even cleaner: remove SourceDir? No, Preflight needs SourceDir.
		// Verify ClearDestination itself succeeds by stopping via observer right after ClearDestination!
		class FStopAfterClearObserver : public IAssetMoverRunObserver
		{
		public:
			bool bClearDone = false;
			virtual void OnReport(const FAssetMoverReport& InReport) override
			{
				for (const FAssetMoverStage& Stage : InReport.Stages)
				{
					if (Stage.Name == TEXT("ClearDestination") && Stage.Status == TEXT("done"))
					{
						bClearDone = true;
					}
				}
			}
			virtual bool IsStopRequested() const override { return bClearDone; }
		};
		FStopAfterClearObserver Observer;
		FAssetMoverPipeline Pipeline(Job, Options, &Observer);
		Pipeline.Run();
		TestTrue(TEXT("ClearDestination completed on partial-delete subset"), Observer.bClearDone);
		// A stop request cannot land between ClearDestination and Move (the old pack is gone, so the new one must be published).
		TestFalse(TEXT("old destination files were cleared"), Files.FileExists(*(DestDir / TEXT("A.bin"))) || Files.FileExists(*(DestDir / TEXT("B.bin"))));
		TestTrue(TEXT("the move was not skipped after the destination was cleared"), Files.FileExists(*(DestDir / TEXT("New.bin"))));
	}
	// Put the layout back for the checks below: Move published the source into the destination.
	Files.DeleteDirectory(*DestDir, false, true);
	Files.DeleteDirectory(*SourceDir, false, true);
	TestTrue(TEXT("re-seeded source"), FFileHelper::SaveStringToFile(TEXT("src"), *(SourceDir / TEXT("New.bin"))));

	// 4. When backup-manifest.json exists and a backed-up Replaced/Content file is missing/corrupted,
	// StageClearDestination must refuse BEFORE deleting even if live destination is a valid subset.
	FAssetMoverBackupManifest ClearManifest;
	TestTrue(TEXT("built manifest for ClearDestinationGuard"), BuildBackupManifest(BackupDir, { TEXT("Source"), TEXT("Replaced/Content") }, ClearManifest, Error));
	TestTrue(TEXT("saved manifest for ClearDestinationGuard"), SaveJson(ClearManifest, JobDir / TEXT("backup-manifest.json")));
	TestTrue(TEXT("recreated subset dest A.bin"), FFileHelper::SaveStringToFile(TEXT("dest-a"), *(DestDir / TEXT("A.bin"))));
	TestTrue(TEXT("corrupted backed-up Replaced/Content/B.bin"), FFileHelper::SaveStringToFile(TEXT("corrupt"), *(BackupDir / TEXT("Replaced/Content/B.bin"))));
	TestTrue(TEXT("live subset still matches uncorrupted A.bin"), HaveIdenticalSubsetFiles(DestDir, BackupDir / TEXT("Replaced/Content")));
	TestTrue(TEXT("rewrote report for manifest guard"), WriteStoppedAfterBackup());
	{
		FAssetMoverPipeline Pipeline(Job, Options);
		TestEqual(TEXT("StageClearDestination refuses when backup manifest verification fails"), Pipeline.Run(), 1);
		TestTrue(TEXT("live destination subset survived untouched"), Files.FileExists(*(DestDir / TEXT("A.bin"))));
	}

	// 5. An ordinary file (not directory) at DestDir is rejected by StagePreflight and StageClearDestination and is NEVER deleted.
	TestTrue(TEXT("restored backed-up Replaced/Content/B.bin"), FFileHelper::SaveStringToFile(TEXT("dest-b"), *(BackupDir / TEXT("Replaced/Content/B.bin"))));
	TestTrue(TEXT("rebuilt valid manifest"), BuildBackupManifest(BackupDir, { TEXT("Source"), TEXT("Replaced/Content") }, ClearManifest, Error));
	TestTrue(TEXT("resaved valid manifest"), SaveJson(ClearManifest, JobDir / TEXT("backup-manifest.json")));
	Files.DeleteDirectory(*DestDir, false, true);
	TestTrue(TEXT("created ordinary file at DestDir"), FFileHelper::SaveStringToFile(TEXT("ordinary-file-keep"), *DestDir));
	TestTrue(TEXT("rewrote report for preflight ordinary-file check"), WriteStoppedAfterBackup());
	{
		FAssetMoverPipeline Pipeline(Job, Options);
		TestEqual(TEXT("StagePreflight rejects ordinary file at DestDir"), Pipeline.Run(), 1);
		FString KeptFile;
		TestTrue(TEXT("ordinary file at DestDir survived StagePreflight"),
			Files.FileExists(*DestDir) && FFileHelper::LoadFileToString(KeptFile, *DestDir) && KeptFile == TEXT("ordinary-file-keep"));
	}
	Files.Delete(*DestDir, false, true, true);
	TestTrue(TEXT("rewrote report for ClearDestination ordinary-file check"), WriteStoppedAfterBackup());
	{
		class FCreateFileBeforeClearObserver : public IAssetMoverRunObserver
		{
		public:
			FString TargetPath;
			bool bInjected = false;
			virtual void OnReport(const FAssetMoverReport& InReport) override
			{
				if (bInjected)
				{
					return;
				}
				for (const FAssetMoverStage& Stage : InReport.Stages)
				{
					if (Stage.Name == TEXT("ClearDestination") && Stage.Status == TEXT("running"))
					{
						bInjected = FFileHelper::SaveStringToFile(TEXT("ordinary-file-keep-2"), *TargetPath);
						break;
					}
				}
			}
		};
		FCreateFileBeforeClearObserver InjectObserver;
		InjectObserver.TargetPath = DestDir;
		FAssetMoverPipeline Pipeline(Job, Options, &InjectObserver);
		TestEqual(TEXT("StageClearDestination rejects ordinary file at DestDir"), Pipeline.Run(), 1);
		TestTrue(TEXT("observer injected ordinary file before StageClearDestination"), InjectObserver.bInjected);
		FString KeptFile;
		TestTrue(TEXT("ordinary file at DestDir was NOT deleted by StageClearDestination"),
			Files.FileExists(*DestDir) && FFileHelper::LoadFileToString(KeptFile, *DestDir) && KeptFile == TEXT("ordinary-file-keep-2"));
	}
	Files.Delete(*DestDir, false, true, true);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverRollbackCompletenessTest,
	"AssetMover.Recovery.RollbackCompleteness",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverRollbackCompletenessTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Right(12).ToLower();
	const FString SourcePath = TEXT("/Game/_AMRbSrc_") + Tag;
	const FString DestPath = TEXT("/Game/_AMRbDst_") + Tag;
	// The registry can scan Content after this test ends. Use a real package instead of suppressing
	// errors about placeholder bytes, which can arrive during the next test.
	TArray<uint8> MeshBytes;
	if (!TestTrue(TEXT("read a sample mesh"), FFileHelper::LoadFileToArray(MeshBytes, *(FPaths::EngineContentDir() / TEXT("BasicShapes/Cube.uasset")))))
	{
		return false;
	}
	FString SourceDir, DestDir, SourceActorsDir;
	if (!TestTrue(TEXT("mapped source"), ContentPathToDirectory(SourcePath, SourceDir))
		|| !TestTrue(TEXT("mapped dest"), ContentPathToDirectory(DestPath, DestDir))
		|| !TestTrue(TEXT("mapped restored actors"), ContentPathToDirectory(GetExternalActorsPath(SourcePath), SourceActorsDir)))
	{
		return false;
	}
	const FString JobId = MakeJobId();
	const FString JobDir = GetJobDirectory(JobId);
	const FString BackupDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups")) / JobId;
	ON_SCOPE_EXIT
	{
		Files.DeleteDirectory(*SourceDir, false, true);
		Files.DeleteDirectory(*DestDir, false, true);
		Files.DeleteDirectory(*SourceActorsDir, false, true);
		TestFalse(TEXT("no restored test actors left in Content"), Files.DirectoryExists(*SourceActorsDir));
		Files.DeleteDirectory(*JobDir, false, true);
		Files.DeleteDirectory(*BackupDir, false, true);
	};

	TestTrue(TEXT("created moved dest file"), FFileHelper::SaveStringToFile(TEXT("moved-copy"), *(DestDir / TEXT("Mesh.bin"))));
	TestTrue(TEXT("created backup source file"), FFileHelper::SaveStringToFile(TEXT("original-copy"), *(BackupDir / TEXT("Source/Mesh.bin"))));

	FAssetMoverJob Job;
	Job.JobId = JobId;
	Job.Source = SourcePath;
	Job.Destination = DestPath;
	Job.bBackup = true;

	FAssetMoverBackupManifest Manifest;
	FString Error;
	TestTrue(TEXT("built manifest"), BuildBackupManifest(BackupDir, { TEXT("Source") }, Manifest, Error));
	TestTrue(TEXT("saved manifest"), SaveJson(Manifest, JobDir / TEXT("backup-manifest.json")));

	auto WriteMoveReport = [&](bool bWithBackupRoots, bool bReplace, const FString& BackupDetail)
	{
		FAssetMoverReport Report;
		Report.Job = Job;
		Report.Job.bReplaceExisting = bReplace;
		Report.ProjectFile = GetProjectFileFull();
		Report.Status = TEXT("succeeded");
		Report.BackupDir = BackupDir;
		Report.BackedUpSubdirs = { TEXT("Source") };
		if (bWithBackupRoots)
		{
			FAssetMoverBackupRoot RootEntry;
			RootEntry.Subdir = TEXT("Source");
			RootEntry.Files = 1;
			RootEntry.Bytes = 13;
			Report.BackupRoots.Add(RootEntry);
		}
		FAssetMoverStage BackupStage;
		BackupStage.Name = TEXT("Backup");
		BackupStage.Status = TEXT("done");
		BackupStage.Detail = BackupDetail;
		Report.Stages.Add(BackupStage);
		if (bReplace)
		{
			FAssetMoverStage ClearStage;
			ClearStage.Name = TEXT("ClearDestination");
			ClearStage.Status = TEXT("done");
			Report.Stages.Add(ClearStage);
		}
		return SaveJson(Report, JobDir / TEXT("report.json"));
	};

	FAssetMoverRunOptions RollbackOptions;
	RollbackOptions.bRollback = true;
	RollbackOptions.bIgnoreRunningEditors = true;

	// 1. Swapping a backup file with a larger different file must block rollback BEFORE parking DestDir.
	AddExpectedError(TEXT("Backup verification failed: backup file"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("is missing or unreadable, so legacy backup completeness cannot be verified"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("fewer than the 5 files recorded by Backup"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("fewer than the 2 replaced files recorded by Backup"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("Rollback blocked: expected backup package"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("OS metadata file\\(s\\) added after the move, so it cannot be confirmed"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("including OS metadata files added after the move, so it cannot be confirmed"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 7);
	TestTrue(TEXT("wrote modern report"), WriteMoveReport(true, false, TEXT("1 files, 0.0 MB")));
	Files.Delete(*(BackupDir / TEXT("Source/Mesh.bin")), false, true, true);
	TestTrue(TEXT("wrote larger impostor file"), FFileHelper::SaveStringToFile(TEXT("much-larger-impostor-file"), *(BackupDir / TEXT("Source/Impostor.bin"))));
	{
		FAssetMoverPipeline Pipeline(Job, RollbackOptions);
		TestEqual(TEXT("rollback rejects swapped backup file"), Pipeline.Run(), 1);
		TestTrue(TEXT("live destination was not parked when backup failed validation"), Files.FileExists(*(DestDir / TEXT("Mesh.bin"))));
	}
	Files.Delete(*(BackupDir / TEXT("Source/Impostor.bin")), false, true, true);
	TestTrue(TEXT("restored real backup file"), FFileHelper::SaveStringToFile(TEXT("original-copy"), *(BackupDir / TEXT("Source/Mesh.bin"))));

	// 2. Legacy v0.1.0 report with unreadable inventory.json must block rollback.
	Files.Delete(*(JobDir / TEXT("backup-manifest.json")), false, true, true);
	TestTrue(TEXT("wrote legacy report"), WriteMoveReport(false, false, TEXT("1 files, 0.0 MB")));
	TestTrue(TEXT("wrote corrupt inventory"), FFileHelper::SaveStringToFile(TEXT("{not valid json"), *(JobDir / TEXT("inventory.json"))));
	{
		FAssetMoverPipeline Pipeline(Job, RollbackOptions);
		TestEqual(TEXT("legacy rollback rejects unreadable inventory.json"), Pipeline.Run(), 1);
		TestTrue(TEXT("live destination untouched"), Files.FileExists(*(DestDir / TEXT("Mesh.bin"))));
	}

	// 3. Legacy v0.1.0 -Replace report missing Replaced/ExternalActors (total files < Backup stage Detail count) must block.
	FAssetMoverInventory LegacyInv;
	LegacyInv.ContentFiles = 1;
	TestTrue(TEXT("wrote valid legacy inventory"), SaveJson(LegacyInv, JobDir / TEXT("inventory.json")));
	TestTrue(TEXT("created Replaced/Content only"), FFileHelper::SaveStringToFile(TEXT("old"), *(BackupDir / TEXT("Replaced/Content/Old.bin"))));
	TestTrue(TEXT("wrote legacy replace report expecting 5 total files"), WriteMoveReport(false, true, TEXT("5 files, 0.0 MB")));
	{
		FAssetMoverJob ReplaceJob = Job;
		ReplaceJob.bReplaceExisting = true;
		FAssetMoverPipeline Pipeline(ReplaceJob, RollbackOptions);
		TestEqual(TEXT("legacy replace rollback catches missing Replaced/ExternalActors via total count"), Pipeline.Run(), 1);
	}
	Files.DeleteDirectory(*(BackupDir / TEXT("Replaced")), false, true);

	// 4. Legacy v0.1.0 report whose backup includes a .DS_Store (counted in v0.1.0 inventory/Backup totals) must succeed.
	TestTrue(TEXT("added .DS_Store to legacy backup"), FFileHelper::SaveStringToFile(TEXT("finder"), *(BackupDir / TEXT("Source/.DS_Store"))));
	FAssetMoverInventory LegacyMetaInv;
	LegacyMetaInv.ContentFiles = 2; // Mesh.bin + .DS_Store as counted by v0.1.0
	TestTrue(TEXT("wrote legacy inventory with .DS_Store counted"), SaveJson(LegacyMetaInv, JobDir / TEXT("inventory.json")));
	TestTrue(TEXT("wrote legacy report expecting 2 total files"), WriteMoveReport(false, false, TEXT("2 files, 0.0 MB")));
	{
		FAssetMoverPipeline Pipeline(Job, RollbackOptions);
		TestEqual(TEXT("legacy v0.1.0 rollback succeeds when recorded counts include .DS_Store"), Pipeline.Run(), 0);
		FString Restored;
		TestTrue(TEXT("legacy rollback restored original source file"), FFileHelper::LoadFileToString(Restored, *(SourceDir / TEXT("Mesh.bin"))) && Restored == TEXT("original-copy"));
	}
	// Reset live dirs for modern manifest rollback test.
	Files.DeleteDirectory(*SourceDir, false, true);
	Files.DeleteDirectory(*(JobDir / TEXT("rollback")), false, true);
	TestTrue(TEXT("recreated moved dest file"), FFileHelper::SaveStringToFile(TEXT("moved-copy"), *(DestDir / TEXT("Mesh.bin"))));

	// 5. Intact manifest backup with an extra .DS_Store succeeds, restores original bytes, and clears leftover restore-in-progress.txt.
	// Also verify that rollback/started.txt with Status != "rolled_back" marks a new FAssetMoverPipeline instance unsafe to relaunch
	// until rollback finishes (Status == "rolled_back").
	TestTrue(TEXT("restored manifest"), SaveJson(Manifest, JobDir / TEXT("backup-manifest.json")));
	TestTrue(TEXT("wrote modern report again"), WriteMoveReport(true, false, TEXT("1 files, 0.0 MB")));
	TestTrue(TEXT("seeded rollback/started.txt before rollback finished"),
		WriteTextAtomically(JobDir / TEXT("rollback/started.txt"), Job.JobId));
	TestTrue(TEXT("rollback/started.txt with Status != rolled_back marks new pipeline unsafe to relaunch"),
		FAssetMoverPipeline(Job, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
	{
		FAssetMoverReport FailedRollbackReport;
		if (TestTrue(TEXT("loaded report for failed rollback check"), LoadJson(FailedRollbackReport, JobDir / TEXT("report.json"))))
		{
			FailedRollbackReport.Status = TEXT("failed");
			TestTrue(TEXT("saved failed status with rollback/started.txt present"), SaveJson(FailedRollbackReport, JobDir / TEXT("report.json")));
			TestTrue(TEXT("failed rollback with rollback/started.txt marks new pipeline unsafe to relaunch"),
				FAssetMoverPipeline(Job, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
		}
	}
	TestTrue(TEXT("wrote leftover restore-in-progress.txt before rollback"),
		WriteTextAtomically(JobDir / TEXT("restore-in-progress.txt"), DestPath + TEXT("/Maps/Demo")));
	{
		FAssetMoverPipeline Pipeline(Job, RollbackOptions);
		TestEqual(TEXT("rollback succeeds with .DS_Store present"), Pipeline.Run(), 0);
		FString Restored;
		TestTrue(TEXT("original source file restored byte-identical"), FFileHelper::LoadFileToString(Restored, *(SourceDir / TEXT("Mesh.bin"))) && Restored == TEXT("original-copy"));
		TestFalse(TEXT("destination was parked away"), Files.DirectoryExists(*DestDir));
		TestFalse(TEXT("successful rollback deleted leftover restore-in-progress.txt"),
			Files.FileExists(*(JobDir / TEXT("restore-in-progress.txt"))));
		TestTrue(TEXT("rollback/started.txt remains recorded after rollback"),
			Files.FileExists(*(JobDir / TEXT("rollback/started.txt"))));
		TestFalse(TEXT("completed rollback pipeline is safe to relaunch"), Pipeline.IsUnsafeToRelaunch());
		TestFalse(TEXT("fresh pipeline is safe to relaunch after rollback finished with Status == rolled_back"),
			FAssetMoverPipeline(Job, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
	}

	// 5b. A lingering restore-in-progress.txt on an already-rolled_back job does NOT block relaunch (and early-exit Run() cleans it up);
	// whereas a different unfinished job's restore-in-progress.txt DOES cause a brand-new job's IsUnsafeToRelaunch() to return true.
	TestTrue(TEXT("seeded lingering restore-in-progress.txt on rolled_back job"),
		WriteTextAtomically(JobDir / TEXT("restore-in-progress.txt"), DestPath + TEXT("/Maps/Demo")));
	TestFalse(TEXT("lingering restore-in-progress.txt on rolled_back job does not block relaunch"),
		FAssetMoverPipeline(Job, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
	{
		FAssetMoverJob BrandNewJob;
		BrandNewJob.JobId = MakeJobId();
		BrandNewJob.Source = SourcePath;
		BrandNewJob.Destination = DestPath;
		TestFalse(TEXT("lingering restore-in-progress.txt on rolled_back job does not block brand-new job relaunch"),
			FAssetMoverPipeline(BrandNewJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
	}
	{
		FAssetMoverPipeline AlreadyRolledBackPipeline(Job, FAssetMoverRunOptions());
		TestEqual(TEXT("re-running rolled_back job exits 0"), AlreadyRolledBackPipeline.Run(), 0);
		TestFalse(TEXT("rolled_back early-exit deleted lingering restore-in-progress.txt"),
			Files.FileExists(*(JobDir / TEXT("restore-in-progress.txt"))));
	}
	{
		const FString OtherIncompleteJobId = MakeJobId();
		const FString OtherIncompleteJobDir = GetJobDirectory(OtherIncompleteJobId);
		ON_SCOPE_EXIT { Files.DeleteDirectory(*OtherIncompleteJobDir, false, true); };
		TestTrue(TEXT("seeded restore-in-progress.txt in another unfinished job"),
			WriteTextAtomically(OtherIncompleteJobDir / TEXT("restore-in-progress.txt"), DestPath + TEXT("/Maps/Other")));
		FAssetMoverJob BrandNewJob;
		BrandNewJob.JobId = MakeJobId();
		BrandNewJob.Source = SourcePath;
		BrandNewJob.Destination = DestPath;
		TestTrue(TEXT("another unfinished job's restore-in-progress.txt causes brand-new job's IsUnsafeToRelaunch() to return true"),
			FAssetMoverPipeline(BrandNewJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
		// A restore that finished but could not remove its marker recorded that in restore-complete.txt; it no longer blocks.
		TestTrue(TEXT("seeded restore-complete.txt for the same map"),
			WriteTextAtomically(OtherIncompleteJobDir / TEXT("restore-complete.txt"), DestPath + TEXT("/Maps/Other")));
		TestFalse(TEXT("a finished restore whose marker stayed does not block relaunch"),
			FAssetMoverPipeline(BrandNewJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
		TestTrue(TEXT("seeded restore-complete.txt for another map"),
			WriteTextAtomically(OtherIncompleteJobDir / TEXT("restore-complete.txt"), DestPath + TEXT("/Maps/Earlier")));
		TestTrue(TEXT("a record for another map does not finish this restore"),
			FAssetMoverPipeline(BrandNewJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
	}

	// 6. Legacy v0.1.0 per-package existence check: a .DS_Store with matching file count must NOT mask a deleted .uasset,
	// whereas an intact .uasset alongside .DS_Store succeeds.
	Files.Delete(*(JobDir / TEXT("backup-manifest.json")), false, true, true);
	Files.DeleteDirectory(*SourceDir, false, true);
	Files.DeleteDirectory(*(JobDir / TEXT("rollback")), false, true);
	Files.DeleteDirectory(*(BackupDir / TEXT("Source")), false, true);
	TestTrue(TEXT("created moved dest uasset"), FFileHelper::SaveArrayToFile(MeshBytes, *(DestDir / TEXT("Mesh.uasset"))));
	TestTrue(TEXT("wrote .DS_Store in place of deleted Mesh.uasset"), FFileHelper::SaveStringToFile(TEXT("finder"), *(BackupDir / TEXT("Source/.DS_Store"))));

	FAssetMoverInventory LegacyPkgInv;
	LegacyPkgInv.ContentFiles = 1;
	FAssetMoverPackage MeshPkg;
	MeshPkg.PackageName = SourcePath + TEXT("/Mesh");
	MeshPkg.bIsMap = false;
	LegacyPkgInv.Packages.Add(MeshPkg);
	TestTrue(TEXT("wrote legacy inventory with Mesh package"), SaveJson(LegacyPkgInv, JobDir / TEXT("inventory.json")));
	TestTrue(TEXT("wrote legacy report expecting 1 file"), WriteMoveReport(false, false, TEXT("1 files, 0.0 MB")));
	{
		FAssetMoverPipeline Pipeline(Job, RollbackOptions);
		TestEqual(TEXT("legacy rollback fails when Mesh.uasset was replaced by .DS_Store"), Pipeline.Run(), 1);
		TestTrue(TEXT("live destination Mesh.uasset untouched"), Files.FileExists(*(DestDir / TEXT("Mesh.uasset"))));
	}

	TestTrue(TEXT("restored Mesh.uasset in legacy backup alongside .DS_Store"), FFileHelper::SaveArrayToFile(MeshBytes, *(BackupDir / TEXT("Source/Mesh.uasset"))));
	LegacyPkgInv.ContentFiles = 2;
	TestTrue(TEXT("updated legacy inventory count to 2"), SaveJson(LegacyPkgInv, JobDir / TEXT("inventory.json")));
	TestTrue(TEXT("wrote legacy report expecting 2 files"), WriteMoveReport(false, false, TEXT("2 files, 0.0 MB")));
	{
		FAssetMoverPipeline Pipeline(Job, RollbackOptions);
		TestEqual(TEXT("legacy rollback succeeds when Mesh.uasset and .DS_Store both exist"), Pipeline.Run(), 0);
		TArray<uint8> RestoredUasset;
		TestTrue(TEXT("Mesh.uasset restored from legacy backup"),
			FFileHelper::LoadFileToArray(RestoredUasset, *(SourceDir / TEXT("Mesh.uasset"))) && RestoredUasset == MeshBytes);
	}

	// 7. Legacy v0.1.0 -Replace backup missing a file in Replaced/ExternalActors while .DS_Store was added in Source/
	// (keeping total BackupDir file count equal to RecordedTotal) must still fail rollback.
	Files.DeleteDirectory(*SourceDir, false, true);
	Files.DeleteDirectory(*(JobDir / TEXT("rollback")), false, true);
	Files.DeleteDirectory(*(BackupDir / TEXT("Replaced")), false, true);
	TestTrue(TEXT("recreated moved dest uasset for replace check"), FFileHelper::SaveArrayToFile(MeshBytes, *(DestDir / TEXT("Mesh.uasset"))));
	TestTrue(TEXT("created Replaced/Content/Old.uasset only (missing Replaced/ExternalActors file)"),
		FFileHelper::SaveStringToFile(TEXT("old-dest"), *(BackupDir / TEXT("Replaced/Content/Old.uasset"))));
	FAssetMoverInventory LegacyReplaceInv;
	LegacyReplaceInv.ContentFiles = 1; // Original Source had only Mesh.uasset; Source/.DS_Store was added later
	LegacyReplaceInv.Packages.Add(MeshPkg);
	TestTrue(TEXT("wrote legacy replace inventory"), SaveJson(LegacyReplaceInv, JobDir / TEXT("inventory.json")));
	// Backup originally recorded 1 Source file + 2 Replaced files = 3 total; BackupDir currently has 2 in Source + 1 in Replaced = 3 total.
	TestTrue(TEXT("wrote legacy replace report expecting 3 total files"), WriteMoveReport(false, true, TEXT("3 files, 0.0 MB")));
	{
		FAssetMoverJob ReplaceJob = Job;
		ReplaceJob.bReplaceExisting = true;
		FAssetMoverPipeline Pipeline(ReplaceJob, RollbackOptions);
		TestEqual(TEXT("legacy replace rollback fails when Source/.DS_Store masks missing Replaced/ExternalActors file"), Pipeline.Run(), 1);
		TestTrue(TEXT("live destination Mesh.uasset untouched after blocked replace rollback"), Files.FileExists(*(DestDir / TEXT("Mesh.uasset"))));
	}

	// 8. The same masking inside Replaced itself: an OS metadata file stands in for the missing actor package. The report has no
	// save time, so the save made by the earlier refused rollback must not be taken for when the backup was written.
	Files.Delete(*(BackupDir / TEXT("Source/.DS_Store")), false, true, true);
	TestTrue(TEXT("wrote .DS_Store inside Replaced/ExternalActors"), FFileHelper::SaveStringToFile(TEXT("meta"), *(BackupDir / TEXT("Replaced/ExternalActors/.DS_Store"))));
	Files.DeleteDirectory(*(JobDir / TEXT("rollback")), false, true);
	TestTrue(TEXT("rewrote legacy replace report"), WriteMoveReport(false, true, TEXT("3 files, 0.0 MB")));
	{
		FAssetMoverJob ReplaceJob = Job;
		ReplaceJob.bReplaceExisting = true;
		FAssetMoverPipeline Pipeline(ReplaceJob, RollbackOptions);
		TestEqual(TEXT("legacy replace rollback fails when .DS_Store in Replaced stands in for a missing file"), Pipeline.Run(), 1);
		TestTrue(TEXT("live destination Mesh.uasset still untouched"), Files.FileExists(*(DestDir / TEXT("Mesh.uasset"))));
	}

	// 9. The same masking in the plain ExternalActors backup tree.
	Files.DeleteDirectory(*(BackupDir / TEXT("Replaced")), false, true);
	Files.DeleteDirectory(*(JobDir / TEXT("rollback")), false, true);
	TestTrue(TEXT("wrote one actor file"), FFileHelper::SaveStringToFile(TEXT("actor"), *(BackupDir / TEXT("ExternalActors/A.bin"))));
	TestTrue(TEXT("wrote .DS_Store in ExternalActors"), FFileHelper::SaveStringToFile(TEXT("meta"), *(BackupDir / TEXT("ExternalActors/.DS_Store"))));
	LegacyReplaceInv.ExternalActorFiles = 2;
	TestTrue(TEXT("wrote inventory expecting two actor files"), SaveJson(LegacyReplaceInv, JobDir / TEXT("inventory.json")));
	TestTrue(TEXT("wrote legacy report with actors"), WriteMoveReport(false, false, TEXT("3 files, 0.0 MB")));
	{
		FAssetMoverPipeline Pipeline(Job, RollbackOptions);
		TestEqual(TEXT("legacy rollback fails when .DS_Store stands in for a missing actor file"), Pipeline.Run(), 1);
		TestTrue(TEXT("live destination Mesh.uasset still untouched after actor check"), Files.FileExists(*(DestDir / TEXT("Mesh.uasset"))));
	}

	// 10. The same folder when the .DS_Store was already there when the v0.1.0 job last saved its report: the backup copied it, so it
	// counts toward the recorded total.
	{
		FAssetMoverReport Legacy;
		if (TestTrue(TEXT("read legacy report for the dated case"), LoadJson(Legacy, JobDir / TEXT("report.json"))))
		{
			// As a v0.1.0 report saved after the metadata file was written (no save by this version yet).
			Legacy.UpdatedUtc = (FDateTime::UtcNow() + FTimespan::FromHours(1)).ToIso8601();
			Legacy.LegacyUpdatedUtc.Reset();
			Legacy.bLegacyUpdatedUnknown = false;
			TestTrue(TEXT("saved legacy report saved after the metadata file"), SaveJson(Legacy, JobDir / TEXT("report.json")));
		}
		Files.DeleteDirectory(*(JobDir / TEXT("rollback")), false, true);
		FAssetMoverPipeline Pipeline(Job, RollbackOptions);
		TestEqual(TEXT("a metadata file copied with the backup does not block the rollback"), Pipeline.Run(), 0);
		TestTrue(TEXT("the legacy actor was restored"), Files.FileExists(*(SourceActorsDir / TEXT("A.bin"))));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverRetrySnapshotGuardTest,
	"AssetMover.Recovery.RetrySnapshotGuard",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverRetrySnapshotGuardTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	const FScopedDefaultEngineIni KeepDefaultEngineIni;
	IFileManager& Files = IFileManager::Get();
	const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
	const FString SourcePath = TEXT("/Game/_AMRetrySrc_") + Tag;
	const FString DestPath = TEXT("/Game/_AMRetryDst_") + Tag;
	const FString MapName = DestPath + TEXT("/Maps/Demo");
	const FString JobId = MakeJobId();
	const FString JobDir = GetJobDirectory(JobId);
	const FString SnapshotDir = JobDir / TEXT("snapshots/Maps/Demo");
	ON_SCOPE_EXIT
	{
		FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*(SnapshotDir / TEXT("complete.txt")), false);
		Files.DeleteDirectory(*JobDir, false, true);
	};

	FAssetMoverJob Job;
	Job.JobId = JobId;
	Job.Source = SourcePath;
	Job.Destination = DestPath;

	FAssetMoverReport Report;
	Report.Job = Job;
	Report.Status = TEXT("succeeded_with_warnings");
	FAssetMoverMapResult MapResult;
	MapResult.PackageName = MapName;
	MapResult.bRestored = true;
	Report.Maps.Add(MapResult);
	TestTrue(TEXT("wrote report"), SaveJson(Report, JobDir / TEXT("report.json")));

	// Create a stale complete.txt and make SnapshotDir read-only (on Unix chmod 0555 prevents both creating committed.txt and unlinking complete.txt).
	TestTrue(TEXT("wrote stale complete.txt"), WriteTextAtomically(SnapshotDir / TEXT("complete.txt"), MapName));
#if PLATFORM_UNIX || PLATFORM_MAC
	AddExpectedError(TEXT("could not invalidate stale snapshot marker"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("previous map snapshot marker could not be invalidated"), EAutomationExpectedErrorFlags::Contains, 1);
	chmod(TCHAR_TO_UTF8(*SnapshotDir), 0555);
	ON_SCOPE_EXIT { chmod(TCHAR_TO_UTF8(*SnapshotDir), 0755); };

	FAssetMoverRunOptions RetryOptions;
	RetryOptions.bRetry = true;
	RetryOptions.bIgnoreRunningEditors = true;
	FAssetMoverPipeline Pipeline(Job, RetryOptions);
	TestEqual(TEXT("retry aborts when stale snapshot marker cannot be invalidated"), Pipeline.Run(), 1);
	FAssetMoverReport After;
	TestTrue(TEXT("original report.json was not overwritten with stripped Maps"), LoadJson(After, JobDir / TEXT("report.json")));
	TestEqual(TEXT("restored map entry preserved on disk"), After.Maps.Num(), 1);

	// Part 2: Interrupted snapshot restore parks live files OUTSIDE SnapshotDir, restores _BuiltData for modern snapshots,
	// leaves live _BuiltData untouched for legacy v0.1.0 snapshots, preserves parked live files after SnapshotDir is deleted,
	// and on mid-restore failure puts parked files back and marks the pipeline unsafe to relaunch.
	chmod(TCHAR_TO_UTF8(*SnapshotDir), 0755);
	TestTrue(TEXT("marked snapshot modern with builtdata=1"), WriteTextAtomically(SnapshotDir / TEXT("complete.txt"), MapName + TEXT("\nbuiltdata=1\n")));
	FString DestDir;
	if (TestTrue(TEXT("mapped retry dest dir"), ContentPathToDirectory(DestPath, DestDir)))
	{
		ON_SCOPE_EXIT { Files.DeleteDirectory(*DestDir, false, true); };
		const FString LiveMap = DestDir / TEXT("Maps/Demo.umap");
		const FString SnapMap = SnapshotDir / TEXT("MapFiles/Demo.umap");
		const FString SnapBuiltData = SnapshotDir / TEXT("MapFiles/Demo_BuiltData.uasset");
		const FString SnapActorDir = SnapshotDir / TEXT("ExternalActors");
		TestTrue(TEXT("wrote live map"), FFileHelper::SaveStringToFile(TEXT("live-newer-bytes"), *LiveMap));
		TestTrue(TEXT("wrote snapshot map"), FFileHelper::SaveStringToFile(TEXT("snapshot-map-bytes"), *SnapMap));
		TestTrue(TEXT("wrote snapshot builtdata"), FFileHelper::SaveStringToFile(TEXT("snapshot-builtdata"), *SnapBuiltData));
		TestTrue(TEXT("wrote snapshot actor file"), FFileHelper::SaveStringToFile(TEXT("actor"), *(SnapActorDir / TEXT("A.uasset"))));

		FAssetMoverInventory Inv;
		FAssetMoverPackage MapPkg;
		MapPkg.PackageName = SourcePath + TEXT("/Maps/Demo");
		MapPkg.bIsMap = true;
		Inv.Packages.Add(MapPkg);
		TestTrue(TEXT("wrote inventory"), SaveJson(Inv, JobDir / TEXT("inventory.json")));

		auto WriteReportBeforeResaveMaps = [&]()
		{
			FAssetMoverReport ResaveReport;
			ResaveReport.Job = Job;
			ResaveReport.ProjectFile = GetProjectFileFull();
			ResaveReport.Status = TEXT("stopped");
			for (const TCHAR* DoneStage : { TEXT("Preflight"), TEXT("Backup"), TEXT("ClearDestination"), TEXT("Move"), TEXT("Redirect"), TEXT("ResaveAssets"), TEXT("RehomeActors") })
			{
				FAssetMoverStage Stage;
				Stage.Name = DoneStage;
				Stage.Status = TEXT("done");
				ResaveReport.Stages.Add(Stage);
			}
			return SaveJson(ResaveReport, JobDir / TEXT("report.json"));
		};

		// 2a. Fail mid-restore by making snapshot ExternalActors/A.uasset unreadable; PutParkedBack must restore LiveMap and set IsUnsafeToRelaunch.
		TestTrue(TEXT("wrote report for failed restore"), WriteReportBeforeResaveMaps());
		chmod(TCHAR_TO_UTF8(*(SnapActorDir / TEXT("A.uasset"))), 0000);
		ON_SCOPE_EXIT { chmod(TCHAR_TO_UTF8(*(SnapActorDir / TEXT("A.uasset"))), 0644); };
		AddExpectedError(TEXT("Could not restore the snapshot of"), EAutomationExpectedErrorFlags::Contains, 2);
		AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 1);
		{
			FAssetMoverRunOptions ResumeOptions;
			ResumeOptions.bIgnoreRunningEditors = true;
			FAssetMoverPipeline FailRestorePipeline(Job, ResumeOptions);
			TestEqual(TEXT("mid-restore failure stops pipeline"), FailRestorePipeline.Run(), 1);
			TestTrue(TEXT("mid-restore failure marks pipeline unsafe to relaunch"), FailRestorePipeline.IsUnsafeToRelaunch());
			FString LiveContent;
			TestTrue(TEXT("PutParkedBack restored live map bytes"), FFileHelper::LoadFileToString(LiveContent, *LiveMap) && LiveContent == TEXT("live-newer-bytes"));
			TestFalse(TEXT("PutParkedBack removed snapshot-only _BuiltData"), Files.FileExists(*(DestDir / TEXT("Maps/Demo_BuiltData.uasset"))));
			TestFalse(TEXT("complete PutParkedBack cleared restore-in-progress.txt"), Files.FileExists(*(JobDir / TEXT("restore-in-progress.txt"))));
		}

		// 2b. Make snapshot ExternalActors readable again: interrupted restore succeeds, restores _BuiltData, deletes SnapshotDir, and keeps parked live files under JobDir/parked/.
		chmod(TCHAR_TO_UTF8(*(SnapActorDir / TEXT("A.uasset"))), 0644);
		Files.DeleteDirectory(*SnapActorDir, false, true);
		TestTrue(TEXT("wrote report for interrupted restore"), WriteReportBeforeResaveMaps());
		{
			class FStopAfterResaveMapsObserver : public IAssetMoverRunObserver
			{
			public:
				bool bDone = false;
				virtual void OnReport(const FAssetMoverReport& InReport) override
				{
					for (const FAssetMoverStage& Stage : InReport.Stages)
					{
						if (Stage.Name == TEXT("ResaveMaps") && Stage.Status == TEXT("done"))
						{
							bDone = true;
						}
					}
				}
				virtual bool IsStopRequested() const override { return bDone; }
			};
			AddExpectedError(TEXT("Package is unloadable"), EAutomationExpectedErrorFlags::Contains, 1);
			AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 1);
			FStopAfterResaveMapsObserver Observer;
			FAssetMoverRunOptions ResumeOptions;
			ResumeOptions.bIgnoreRunningEditors = true;
			FAssetMoverPipeline RestorePipeline(Job, ResumeOptions, &Observer);
			RestorePipeline.Run();
			TestTrue(TEXT("ResaveMaps completed interrupted snapshot restore"), Observer.bDone);
			FString RestoredMap, RestoredBuilt;
			TestTrue(TEXT("snapshot map restored"), FFileHelper::LoadFileToString(RestoredMap, *LiveMap) && RestoredMap == TEXT("snapshot-map-bytes"));
			TestTrue(TEXT("snapshot _BuiltData restored"), FFileHelper::LoadFileToString(RestoredBuilt, *(DestDir / TEXT("Maps/Demo_BuiltData.uasset"))) && RestoredBuilt == TEXT("snapshot-builtdata"));
			TestFalse(TEXT("SnapshotDir was cleaned up after checkpoint"), Files.DirectoryExists(*SnapshotDir));
			TArray<FString> ParkedFound;
			Files.FindFilesRecursive(ParkedFound, *(JobDir / TEXT("parked")), TEXT("Demo.umap"), true, false);
			if (TestEqual(TEXT("parked live map survived SnapshotDir deletion"), ParkedFound.Num(), 1))
			{
				FString ParkedBytes;
				TestTrue(TEXT("parked live map kept original bytes"), FFileHelper::LoadFileToString(ParkedBytes, *ParkedFound[0]) && ParkedBytes == TEXT("live-newer-bytes"));
			}
		}

		// 2c. Legacy v0.1.0 snapshot (complete.txt without builtdata=1, no _BuiltData in snapshot) must restore Demo.umap
		// while leaving live Demo_BuiltData.uasset untouched.
		TestTrue(TEXT("wrote live map for legacy restore"), FFileHelper::SaveStringToFile(TEXT("live-v2"), *LiveMap));
		TestTrue(TEXT("wrote live builtdata"), FFileHelper::SaveStringToFile(TEXT("live-lighting-keep"), *(DestDir / TEXT("Maps/Demo_BuiltData.uasset"))));
		TestTrue(TEXT("wrote legacy snapshot map"), FFileHelper::SaveStringToFile(TEXT("legacy-snap-map"), *SnapMap));
		TestTrue(TEXT("wrote legacy complete.txt without builtdata=1"), WriteTextAtomically(SnapshotDir / TEXT("complete.txt"), MapName));
		TestTrue(TEXT("wrote report for legacy snapshot restore"), WriteReportBeforeResaveMaps());
		{
			class FStopAfterLegacyResaveObserver : public IAssetMoverRunObserver
			{
			public:
				bool bDone = false;
				virtual void OnReport(const FAssetMoverReport& InReport) override
				{
					for (const FAssetMoverStage& Stage : InReport.Stages)
					{
						if (Stage.Name == TEXT("ResaveMaps") && Stage.Status == TEXT("done"))
						{
							bDone = true;
						}
					}
				}
				virtual bool IsStopRequested() const override { return bDone; }
			};
			AddExpectedError(TEXT("Package is unloadable"), EAutomationExpectedErrorFlags::Contains, 1);
			AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 1);
			FStopAfterLegacyResaveObserver LegacyObserver;
			FAssetMoverRunOptions ResumeOptions;
			ResumeOptions.bIgnoreRunningEditors = true;
			FAssetMoverPipeline LegacyPipeline(Job, ResumeOptions, &LegacyObserver);
			LegacyPipeline.Run();
			TestTrue(TEXT("legacy snapshot restore completed"), LegacyObserver.bDone);
			FString RestoredMap, KeptBuiltData;
			TestTrue(TEXT("legacy snapshot map restored"), FFileHelper::LoadFileToString(RestoredMap, *LiveMap) && RestoredMap == TEXT("legacy-snap-map"));
			TestTrue(TEXT("live _BuiltData survived legacy v0.1.0 snapshot restore untouched"),
				FFileHelper::LoadFileToString(KeptBuiltData, *(DestDir / TEXT("Maps/Demo_BuiltData.uasset"))) && KeptBuiltData == TEXT("live-lighting-keep"));
			TestFalse(TEXT("successful snapshot restore cleared restore-in-progress.txt"), Files.FileExists(*(JobDir / TEXT("restore-in-progress.txt"))));
		}

		// 2d. When parking ExternalActors fails while the live folder is still intact (DestinationActorsDir/Maps is read-only),
		// CopyMapFiles must NOT delete the intact live folder during PutParkedBack, must put LiveMap back, and must mark
		// the failed pipeline instance unsafe to relaunch while clearing restore-in-progress.txt once PutParkedBack succeeds.
		FString DestActorsDir;
		if (TestTrue(TEXT("mapped retry dest actors dir"), ContentPathToDirectory(GetExternalActorsPath(DestPath), DestActorsDir)))
		{
			ON_SCOPE_EXIT
			{
				chmod(TCHAR_TO_UTF8(*(DestActorsDir / TEXT("Maps"))), 0755);
				Files.DeleteDirectory(*DestActorsDir, false, true);
			};
			TestTrue(TEXT("wrote live map for failed park"), FFileHelper::SaveStringToFile(TEXT("live-v3"), *LiveMap));
			TestTrue(TEXT("wrote live actor for failed park"), FFileHelper::SaveStringToFile(TEXT("live-actor"), *(DestActorsDir / TEXT("Maps/Demo/Actor.uasset"))));
			TestTrue(TEXT("wrote snapshot map for failed park"), FFileHelper::SaveStringToFile(TEXT("snap-v3"), *SnapMap));
			TestTrue(TEXT("wrote complete.txt for failed park"), WriteTextAtomically(SnapshotDir / TEXT("complete.txt"), MapName));
			TestTrue(TEXT("wrote report for failed park"), WriteReportBeforeResaveMaps());
			chmod(TCHAR_TO_UTF8(*(DestActorsDir / TEXT("Maps"))), 0555);
			if (geteuid() != 0)
			{
				AddExpectedError(TEXT("Could not restore the snapshot of"), EAutomationExpectedErrorFlags::Contains, 2);
				AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 1);
				FAssetMoverRunOptions ResumeOptions;
				ResumeOptions.bIgnoreRunningEditors = true;
				FAssetMoverPipeline FailedParkPipeline(Job, ResumeOptions);
				TestEqual(TEXT("failed park stops pipeline"), FailedParkPipeline.Run(), 1);
				TestTrue(TEXT("failed park marks active pipeline unsafe to relaunch"), FailedParkPipeline.IsUnsafeToRelaunch());
				FString KeptActor, RestoredLiveMap;
				TestTrue(TEXT("intact live actor folder was preserved untouched"),
					FFileHelper::LoadFileToString(KeptActor, *(DestActorsDir / TEXT("Maps/Demo/Actor.uasset"))) && KeptActor == TEXT("live-actor"));
				TestTrue(TEXT("PutParkedBack restored live map bytes after failed park"),
					FFileHelper::LoadFileToString(RestoredLiveMap, *LiveMap) && RestoredLiveMap == TEXT("live-v3"));
				TestFalse(TEXT("restore-in-progress.txt cleared when live folder stayed intact and PutParkedBack succeeded"),
					Files.FileExists(*(JobDir / TEXT("restore-in-progress.txt"))));
			}
			chmod(TCHAR_TO_UTF8(*(DestActorsDir / TEXT("Maps"))), 0755);
			Files.DeleteDirectory(*DestActorsDir, false, true);
			Files.Delete(*(JobDir / TEXT("restore-in-progress.txt")), false, true, true);
		}

		// 2e. When restore-in-progress.txt ALREADY exists (simulating an earlier crash after parking .umap) and LiveMap
		// is already missing, a second failed restore attempt must NOT delete the LiveMap it just copied from snapshot
		// when ParkedFiles is empty, must point to JobDir/parked/<Relative>, and must keep restore-in-progress.txt on disk.
		Files.Delete(*LiveMap, false, true, true);
		Files.Delete(*(DestDir / TEXT("Maps/Demo_BuiltData.uasset")), false, true, true);
		TestTrue(TEXT("seeded pre-existing restore-in-progress.txt"), WriteTextAtomically(JobDir / TEXT("restore-in-progress.txt"), MapName));
		TestTrue(TEXT("wrote snapshot map for second failed restore"), FFileHelper::SaveStringToFile(TEXT("snap-v4"), *SnapMap));
		TestTrue(TEXT("wrote unreadable snapshot actor for second failed restore"),
			FFileHelper::SaveStringToFile(TEXT("actor-v4"), *(SnapActorDir / TEXT("A.uasset"))));
		chmod(TCHAR_TO_UTF8(*(SnapActorDir / TEXT("A.uasset"))), 0000);
		ON_SCOPE_EXIT
		{
			chmod(TCHAR_TO_UTF8(*(SnapActorDir / TEXT("A.uasset"))), 0644);
			Files.DeleteDirectory(*SnapActorDir, false, true);
		};
		TestTrue(TEXT("wrote complete.txt for second failed restore"), WriteTextAtomically(SnapshotDir / TEXT("complete.txt"), MapName + TEXT("\nbuiltdata=1\n")));
		TestTrue(TEXT("wrote report for second failed restore"), WriteReportBeforeResaveMaps());
		if (geteuid() != 0)
		{
			AddExpectedError(TEXT("Could not restore the snapshot of"), EAutomationExpectedErrorFlags::Contains, 2);
			AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 1);
			{
				FAssetMoverRunOptions ResumeOptions;
				ResumeOptions.bIgnoreRunningEditors = true;
				FAssetMoverPipeline SecondFailPipeline(Job, ResumeOptions);
				TestEqual(TEXT("second failed restore stops pipeline"), SecondFailPipeline.Run(), 1);
				FString PreservedSnapMap;
				TestTrue(TEXT("LiveMap copied from snapshot is NOT deleted when ParkedFiles was empty"),
					Files.FileExists(*LiveMap) && FFileHelper::LoadFileToString(PreservedSnapMap, *LiveMap) && PreservedSnapMap == TEXT("snap-v4"));
				const FString ExpectedEarlierParkedDir = JobDir / TEXT("parked/Maps/Demo");
				TestTrue(TEXT("error mentions earlier parked directory under JobDir/parked/Relative"),
					SecondFailPipeline.GetReport().Errors.ContainsByPredicate([&ExpectedEarlierParkedDir](const FString& Err)
					{
						return Err.Contains(ExpectedEarlierParkedDir);
					}));
				TestTrue(TEXT("pre-existing restore-in-progress.txt is preserved across second failed restore"),
					Files.FileExists(*(JobDir / TEXT("restore-in-progress.txt"))));
				TestTrue(TEXT("active pipeline reports IsUnsafeToRelaunch after second failed restore"),
					SecondFailPipeline.IsUnsafeToRelaunch());
			}
			FAssetMoverPipeline FreshAfterSecondFail(Job, FAssetMoverRunOptions());
			TestTrue(TEXT("brand-new pipeline reports IsUnsafeToRelaunch after second failed restore"),
				FreshAfterSecondFail.IsUnsafeToRelaunch());
		}
		chmod(TCHAR_TO_UTF8(*(SnapActorDir / TEXT("A.uasset"))), 0644);
		Files.DeleteDirectory(*SnapActorDir, false, true);
		Files.Delete(*(JobDir / TEXT("restore-in-progress.txt")), false, true, true);
	}
#endif

	// Cross-platform check: restore-in-progress.txt on disk marks a brand-new FAssetMoverPipeline instance unsafe to relaunch.
	const FString RestoreMarkerPath = JobDir / TEXT("restore-in-progress.txt");
	Files.Delete(*RestoreMarkerPath, false, true, true);
	// An unfinished snapshot is itself a reason not to relaunch, unless the report already lists its map as finished (then only
	// the marker's cleanup was interrupted). Set both states up the same way on every platform; the Unix-only part above leaves
	// the report in either state depending on where it stopped.
	{
		FAssetMoverReport Unlisted = Report;
		Unlisted.Maps.Reset();
		TestTrue(TEXT("wrote report without the map"), SaveJson(Unlisted, JobDir / TEXT("report.json")));
		Files.Delete(*(SnapshotDir / TEXT("committed.txt")), false, true, true);
		TestTrue(TEXT("wrote unfinished snapshot marker"), WriteTextAtomically(SnapshotDir / TEXT("complete.txt"), MapName));
		FAssetMoverPipeline UnrestoredSnapshotPipeline(Job, FAssetMoverRunOptions());
		TestTrue(TEXT("unrestored snapshot marks brand-new pipeline unsafe to relaunch"), UnrestoredSnapshotPipeline.IsUnsafeToRelaunch());
		TestTrue(TEXT("wrote report listing the map as finished"), SaveJson(Report, JobDir / TEXT("report.json")));
		FAssetMoverPipeline FinishedMapPipeline(Job, FAssetMoverRunOptions());
		TestFalse(TEXT("a snapshot of a map the report lists as finished does not block relaunch"), FinishedMapPipeline.IsUnsafeToRelaunch());
	}
	Files.Delete(*(SnapshotDir / TEXT("complete.txt")), false, true, true);
	{
		FAssetMoverPipeline CleanPipeline(Job, FAssetMoverRunOptions());
		TestFalse(TEXT("fresh pipeline without restore-in-progress.txt is safe to relaunch"), CleanPipeline.IsUnsafeToRelaunch());
	}
	TestTrue(TEXT("wrote persistent restore-in-progress.txt"), WriteTextAtomically(RestoreMarkerPath, MapName));
	{
		FAssetMoverPipeline PersistedGuardPipeline(Job, FAssetMoverRunOptions());
		TestTrue(TEXT("restore-in-progress.txt on disk marks brand-new pipeline unsafe to relaunch"), PersistedGuardPipeline.IsUnsafeToRelaunch());
	}
	Files.Delete(*RestoreMarkerPath, false, true, true);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverBatchSplitCheckpointTest,
	"AssetMover.Recovery.BatchSplitCheckpoint",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverBatchSplitCheckpointTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString BatchId = MakeJobId();
	const FString BatchDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Batches")) / BatchId;
	const FString OldJobId = MakeJobId();
	const FString NewJobId = MakeJobId();
	const FString OldJobDir = GetJobDirectory(OldJobId);
	const FString NewJobDir = GetJobDirectory(NewJobId);
	ON_SCOPE_EXIT
	{
		Files.DeleteDirectory(*BatchDir, false, true);
		Files.DeleteDirectory(*OldJobDir, false, true);
		Files.DeleteDirectory(*NewJobDir, false, true);
	};

	const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
	FAssetMoverJob BatchJob;
	BatchJob.JobId = NewJobId;
	BatchJob.Source = TEXT("/Game/_AMBatchMissing_") + Tag;
	BatchJob.Destination = TEXT("/Game/_AMBatchDst_") + Tag;
	BatchJob.bDryRun = true;

	// Old job was rolled back out of band; batch.json was updated to NewJobId, then a crash occurred before progress.json updated.
	FAssetMoverReport RolledBack;
	RolledBack.Job = BatchJob;
	RolledBack.Job.JobId = OldJobId;
	RolledBack.Status = TEXT("rolled_back");
	TestTrue(TEXT("saved rolled_back old report"), SaveJson(RolledBack, OldJobDir / TEXT("report.json")));

	FAssetMoverBatch Batch;
	Batch.WarningPolicy = TEXT("stop");
	Batch.Jobs.Add(BatchJob);
	TestTrue(TEXT("saved updated batch.json"), SaveJson(Batch, BatchDir / TEXT("batch.json")));

	FAssetMoverBatchProgress Progress;
	Progress.BatchId = BatchId;
	Progress.Status = TEXT("failed");
	Progress.NextJob = 0;
	FAssetMoverBatchItem& Item = Progress.Items.AddDefaulted_GetRef();
	Item.JobId = OldJobId;
	Item.Status = TEXT("rolled_back");
	Item.ReportPath = OldJobDir / TEXT("report.json");
	TestTrue(TEXT("saved stale progress.json"), SaveJson(Progress, BatchDir / TEXT("progress.json")));

	FAssetMoverRunOptions Options;
	Options.bIgnoreRunningEditors = true;
	AddExpectedError(TEXT("The source folder"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 1);
	// RunBatch reconciles progress.json to NewJobId, then runs NewJobId (which fails preflight because source does not exist, which is expected).
	RunBatch(FString(), BatchId, Options);

	FAssetMoverBatchProgress Reconciled;
	TestTrue(TEXT("loaded reconciled batch progress"), LoadJson(Reconciled, BatchDir / TEXT("progress.json")));
	if (TestEqual(TEXT("one batch item"), Reconciled.Items.Num(), 1))
	{
		TestEqual(TEXT("progress.json adopted NewJobId from batch.json"), Reconciled.Items[0].JobId, NewJobId);
		TestEqual(TEXT("new job ran and reported blocked rather than mismatching checkpoint"), Reconciled.Items[0].Status, FString(TEXT("blocked")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverActiveChildTest,
	"AssetMover.Processes.ActiveChildTracking",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverActiveChildTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString JobId = MakeJobId();
	const FString JobDir = GetJobDirectory(JobId);
	ON_SCOPE_EXIT { Files.DeleteDirectory(*JobDir, false, true); };

	// A PID that does not exist must be cleaned up automatically by HasAnyRunningJobChild.
	constexpr uint32 DeadPid = 99999999u;
	TestTrue(TEXT("recorded child pid file"), RecordActiveChild(JobDir, DeadPid, TEXT("UnrealEditor-Cmd"), TEXT("resave-assets")));
	const FString PidFile = JobDir / TEXT("active-children") / FString::Printf(TEXT("%u.pid"), DeadPid);
	TestTrue(TEXT("pid file exists on disk"), Files.FileExists(*PidFile));

	FString Info;
	FAssetMoverJob CheckJob;
	CheckJob.JobId = JobId;
	TestFalse(TEXT("IsUnsafeToRelaunch with dead pid returns false"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
	TestTrue(TEXT("const IsUnsafeToRelaunch leaves stale pid file untouched on disk"), Files.FileExists(*PidFile));
	TestFalse(TEXT("dead pid is not reported as running with bCleanupStale=false"), HasAnyRunningJobChild(&Info, false));
	TestTrue(TEXT("bCleanupStale=false leaves stale pid file untouched on disk"), Files.FileExists(*PidFile));

	TestFalse(TEXT("dead pid is not reported as running"), HasAnyRunningJobChild(&Info));
	TestFalse(TEXT("stale dead pid file was cleaned up"), Files.FileExists(*PidFile));

	TestTrue(TEXT("recorded second pid file"), RecordActiveChild(JobDir, DeadPid, TEXT("UnrealEditor-Cmd"), TEXT("verify")));
	ClearActiveChild(JobDir, DeadPid);
	TestFalse(TEXT("ClearActiveChild removed pid file"), Files.FileExists(*PidFile));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverRelaunchRestoreAndOverlapTest,
	"AssetMover.Safety.RelaunchRestoreAndOverlap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverRelaunchRestoreAndOverlapTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	const FScopedDefaultEngineIni KeepDefaultEngineIni;
	IFileManager& Files = IFileManager::Get();

	// An unfinished map snapshot in any job blocks relaunching the editor, and the reason names that job.
	{
		const FString JobId = MakeJobId();
		const FString JobDir = GetJobDirectory(JobId);
		ON_SCOPE_EXIT { Files.DeleteDirectory(*JobDir, false, true); };
		FAssetMoverJob CheckJob;
		CheckJob.JobId = JobId;
		const FAssetMoverPipeline Pipeline(CheckJob, FAssetMoverRunOptions());
		TestFalse(TEXT("a job with no snapshots is safe to relaunch after"), Pipeline.IsUnsafeToRelaunch());

		const FString SnapshotDir = JobDir / TEXT("snapshots/Sub/MapA");
		TestTrue(TEXT("wrote complete.txt"), FFileHelper::SaveStringToFile(TEXT("/Game/Pack/Sub/MapA\nbuiltdata=1\n"), *(SnapshotDir / TEXT("complete.txt"))));
		FString Reason;
		TestTrue(TEXT("uncommitted snapshot blocks relaunch"), Pipeline.IsUnsafeToRelaunch(&Reason));
		TestTrue(TEXT("reason names the job"), Reason.Contains(JobId));
		TestTrue(TEXT("wrote committed.txt"), FFileHelper::SaveStringToFile(TEXT("/Game/Pack/Sub/MapA"), *(SnapshotDir / TEXT("committed.txt"))));
		TestFalse(TEXT("committed snapshot does not block relaunch"), Pipeline.IsUnsafeToRelaunch());
	}

	// A map whose result is already checkpointed in report.json does not block relaunch just because its marker cleanup was
	// interrupted; a rolled_back job and a package snapshot are handled by status and marker respectively.
	{
		const FString JobId = MakeJobId();
		const FString JobDir = GetJobDirectory(JobId);
		ON_SCOPE_EXIT { Files.DeleteDirectory(*JobDir, false, true); };
		const FString MapName = TEXT("/Game/_AMR11Dst/Maps/Demo");
		FAssetMoverJob CheckJob;
		CheckJob.JobId = JobId;
		CheckJob.Source = TEXT("/Game/_AMR11Src");
		CheckJob.Destination = TEXT("/Game/_AMR11Dst");
		FAssetMoverReport Saved;
		Saved.Job = CheckJob;
		Saved.Status = TEXT("succeeded");
		TestTrue(TEXT("wrote report without the map"), SaveJson(Saved, JobDir / TEXT("report.json")));
		const FString SnapshotDir = JobDir / TEXT("snapshots/Maps/Demo");
		TestTrue(TEXT("wrote complete.txt"), FFileHelper::SaveStringToFile(MapName + TEXT("\nbuiltdata=1\n"), *(SnapshotDir / TEXT("complete.txt"))));
		TestTrue(TEXT("unrecorded map snapshot blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());

		FAssetMoverMapResult MapResult;
		MapResult.PackageName = MapName;
		Saved.Maps.Add(MapResult);
		TestTrue(TEXT("wrote report with the map checkpointed"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestFalse(TEXT("a checkpointed map's stale snapshot marker does not block relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());

		TestTrue(TEXT("wrote package snapshot marker"), FFileHelper::SaveStringToFile(TEXT("/x/y.uasset"), *(JobDir / TEXT("package-snapshot/filename.txt"))));
		FString Reason;
		TestTrue(TEXT("unrecovered package snapshot blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch(&Reason));
		TestTrue(TEXT("reason mentions the package snapshot"), Reason.Contains(TEXT("package snapshot")));

		Saved.Status = TEXT("rolled_back");
		TestTrue(TEXT("wrote rolled_back report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestFalse(TEXT("a rolled_back job never blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
	}

	// A redirect line that ends in "..." without MatchWildcard=true is a literal name, not a working redirect.
	{
		FString Out;
		FString Error;
		const FString Ini = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\")\n");
		TestTrue(TEXT("a wildcard-looking redirect without MatchWildcard is not treated as present"),
			AssetMover::AddRedirectToIniText(Ini, TEXT("/Game/Pack"), TEXT("/Game/Moved"), Out, Error) == ERedirectEdit::Added);
	}

	// Restore refuses a snapshot whose recorded inventory no longer matches, or whose folders are links, before touching live files.
	{
		const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
		const FString SourcePath = TEXT("/Game/_AMR11Src_") + Tag;
		const FString DestPath = TEXT("/Game/_AMR11Dst_") + Tag;
		const FString MapName = DestPath + TEXT("/Maps/Demo");
		const FString JobId = MakeJobId();
		const FString JobDir = GetJobDirectory(JobId);
		const FString SnapshotDir = JobDir / TEXT("snapshots/Maps/Demo");
		FString DestDir;
		const FString ExternalDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / (MakeJobId() + TEXT("-snapext")));
		ON_SCOPE_EXIT
		{
			Files.DeleteDirectory(*JobDir, false, true);
			Files.DeleteDirectory(*ExternalDir, false, true);
			if (!DestDir.IsEmpty())
			{
				Files.DeleteDirectory(*DestDir, false, true);
			}
		};
		FAssetMoverJob Job;
		Job.JobId = JobId;
		Job.Source = SourcePath;
		Job.Destination = DestPath;
		if (TestTrue(TEXT("mapped snapshot test destination"), ContentPathToDirectory(DestPath, DestDir)))
		{
			const FString LiveMap = DestDir / TEXT("Maps/Demo.umap");
			TestTrue(TEXT("wrote live map"), FFileHelper::SaveStringToFile(TEXT("live-bytes"), *LiveMap));
			TestTrue(TEXT("wrote snapshot map"), FFileHelper::SaveStringToFile(TEXT("snapshot-map"), *(SnapshotDir / TEXT("MapFiles/Demo.umap"))));
			TestTrue(TEXT("wrote snapshot actor"), FFileHelper::SaveStringToFile(TEXT("actor"), *(SnapshotDir / TEXT("ExternalActors/A.uasset"))));
			FAssetMoverInventory Inv;
			FAssetMoverPackage MapPkg;
			MapPkg.PackageName = SourcePath + TEXT("/Maps/Demo");
			MapPkg.bIsMap = true;
			Inv.Packages.Add(MapPkg);
			TestTrue(TEXT("wrote inventory"), SaveJson(Inv, JobDir / TEXT("inventory.json")));

			auto WriteReport = [&]()
			{
				FAssetMoverReport ResaveReport;
				ResaveReport.Job = Job;
				ResaveReport.ProjectFile = GetProjectFileFull();
				ResaveReport.Status = TEXT("stopped");
				for (const TCHAR* DoneStage : { TEXT("Preflight"), TEXT("Backup"), TEXT("ClearDestination"), TEXT("Move"), TEXT("Redirect"), TEXT("ResaveAssets"), TEXT("RehomeActors") })
				{
					FAssetMoverStage Stage;
					Stage.Name = DoneStage;
					Stage.Status = TEXT("done");
					ResaveReport.Stages.Add(Stage);
				}
				return SaveJson(ResaveReport, JobDir / TEXT("report.json"));
			};
			// The snapshot holds an ExternalActors folder; a marker that lists files must account for it, so each case gets a line for
			// it unless it already has one (or tests the folder going unrecorded).
			auto ExpectRefused = [&](const TCHAR* What, const FString& Inventory, const TCHAR* ExpectedWords, bool bAddActorsLine = true)
			{
				const bool bAddLine = bAddActorsLine && Inventory.Contains(TEXT("file=")) && !Inventory.Contains(TEXT("folder=ExternalActors"));
				const FString Marker = MapName + TEXT("\nbuiltdata=1\n") + Inventory + (bAddLine ? TEXT("folder=ExternalActors|1|5\n") : TEXT(""));
				TestTrue(*FString::Printf(TEXT("%s: wrote marker"), What), WriteTextAtomically(SnapshotDir / TEXT("complete.txt"), Marker));
				TestTrue(*FString::Printf(TEXT("%s: wrote report"), What), WriteReport());
				FAssetMoverRunOptions ResumeOptions;
				ResumeOptions.bIgnoreRunningEditors = true;
				FAssetMoverPipeline Pipeline(Job, ResumeOptions);
				TestEqual(*FString::Printf(TEXT("%s: stops the pipeline"), What), Pipeline.Run(), 1);
				FString LiveText;
				TestTrue(*FString::Printf(TEXT("%s: live map untouched"), What), FFileHelper::LoadFileToString(LiveText, *LiveMap) && LiveText == TEXT("live-bytes"));
				TestFalse(*FString::Printf(TEXT("%s: nothing was parked"), What), Files.FileExists(*(JobDir / TEXT("restore-in-progress.txt"))));
				TestTrue(*FString::Printf(TEXT("%s: error names the problem"), What),
					Pipeline.GetReport().Errors.ContainsByPredicate([ExpectedWords](const FString& Err) { return Err.Contains(ExpectedWords); }));
			};
			AddExpectedError(TEXT("Could not restore the snapshot of"), EAutomationExpectedErrorFlags::Contains, 0);
			AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 0);
			ExpectRefused(TEXT("map file size changed"), TEXT("file=Demo.umap|999\n"), TEXT("damaged"));
			ExpectRefused(TEXT("map file size with trailing text"), TEXT("file=Demo.umap|12junk\n"), TEXT("damaged"));
			ExpectRefused(TEXT("folder recorded but missing from the snapshot"), TEXT("file=Demo.umap|12\nfolder=ExternalObjects|0|0\n"), TEXT("damaged"));
			ExpectRefused(TEXT("map file size missing"), TEXT("file=Demo.umap|\n"), TEXT("damaged"));
			ExpectRefused(TEXT("marker line without a size"), TEXT("file=Demo.umap\n"), TEXT("damaged"));
			ExpectRefused(TEXT("marker folder with a negative count"), TEXT("file=Demo.umap|12\nfolder=ExternalActors|-1|5\n"), TEXT("damaged"));
			ExpectRefused(TEXT("actor file count changed"), TEXT("file=Demo.umap|12\nfolder=ExternalActors|5|5\n"), TEXT("damaged"));
			ExpectRefused(TEXT("actor bytes changed"), TEXT("file=Demo.umap|12\nfolder=ExternalActors|1|999\n"), TEXT("damaged"));
			// An actor package damaged in place keeps the folder's count and size; the folder's aggregate MD5 catches it.
			{
				const FString SnapshotActorFile = SnapshotDir / TEXT("ExternalActors/A.uasset");
				FString ActorsHash;
				TestTrue(TEXT("hashed the snapshot actors"), ComputeSnapshotFolderHash(SnapshotDir / TEXT("ExternalActors"), ActorsHash));
				TestTrue(TEXT("damaged snapshot actor in place"), FFileHelper::SaveStringToFile(TEXT("actoX"), *SnapshotActorFile));
				ExpectRefused(TEXT("actor bytes changed with the same size"), FString::Printf(TEXT("file=Demo.umap|12\nfolder=ExternalActors|1|5|%s\n"), *ActorsHash), TEXT("damaged"));
				TestTrue(TEXT("restored snapshot actor"), FFileHelper::SaveStringToFile(TEXT("actor"), *SnapshotActorFile));
				ExpectRefused(TEXT("folder hash that is not hex"), TEXT("file=Demo.umap|12\nfolder=ExternalActors|1|5|zz\n"), TEXT("damaged"));
			}
			// A map damaged in place keeps its size; the recorded MD5 catches it before the live map is parked.
			{
				const FString SnapshotMapFile = SnapshotDir / TEXT("MapFiles/Demo.umap");
				const FString GoodHash = LexToString(FMD5Hash::HashFile(*SnapshotMapFile));
				TestEqual(TEXT("snapshot map hash is 32 hex characters"), GoodHash.Len(), 32);
				TestTrue(TEXT("damaged snapshot map in place"), FFileHelper::SaveStringToFile(TEXT("snapshot-maX"), *SnapshotMapFile));
				ExpectRefused(TEXT("map bytes changed with the same size"), FString::Printf(TEXT("file=Demo.umap|12|%s\n"), *GoodHash), TEXT("damaged"));
				TestTrue(TEXT("restored snapshot map"), FFileHelper::SaveStringToFile(TEXT("snapshot-map"), *SnapshotMapFile));
				// A companion package the marker never recorded (an older _BuiltData put into the snapshot later) is not published.
				{
					const FString ExtraFile = SnapshotDir / TEXT("MapFiles/Demo_BuiltData.uasset");
					TestTrue(TEXT("wrote unrecorded built data"), FFileHelper::SaveStringToFile(TEXT("old-built-data"), *ExtraFile));
					ExpectRefused(TEXT("unrecorded companion file"), FString::Printf(TEXT("file=Demo.umap|12|%s\n"), *GoodHash), TEXT("was not recorded"));
					TestTrue(TEXT("removed unrecorded built data"), Files.Delete(*ExtraFile, false, true, true));
				}
#if PLATFORM_LINUX
				// On a case-sensitive file system a file whose name differs from a recorded one only in case is another, unchecked file.
				{
					const FString CaseTwin = SnapshotDir / TEXT("MapFiles/demo.umap");
					TestTrue(TEXT("wrote case twin"), FFileHelper::SaveStringToFile(TEXT("other-map"), *CaseTwin));
					ExpectRefused(TEXT("recorded name in another case"), FString::Printf(TEXT("file=Demo.umap|12|%s\n"), *GoodHash), TEXT("was not recorded"));
					TestTrue(TEXT("removed case twin"), Files.Delete(*CaseTwin, false, true, true));
				}
#endif
				// An actor or object folder the marker has no line for (an older tree copied in later) is not published either.
				ExpectRefused(TEXT("unrecorded actor folder"), FString::Printf(TEXT("file=Demo.umap|12|%s\n"), *GoodHash), TEXT("folder ExternalActors was not recorded"), false);
				ExpectRefused(TEXT("map hash that is not hex"), TEXT("file=Demo.umap|12|zz\n"), TEXT("damaged"));
				ExpectRefused(TEXT("map hash field empty"), TEXT("file=Demo.umap|12|\n"), TEXT("damaged"));
			}
#if PLATFORM_UNIX || PLATFORM_MAC
			// Swap the snapshot's actor folder for a link to a folder with the same file count and size.
			TestTrue(TEXT("wrote external actor"), FFileHelper::SaveStringToFile(TEXT("actor"), *(ExternalDir / TEXT("A.uasset"))));
			const FString SnapActors = FPaths::ConvertRelativePathToFull(SnapshotDir / TEXT("ExternalActors"));
			TestTrue(TEXT("removed real snapshot actors"), Files.DeleteDirectory(*SnapActors, false, true));
			if (TestEqual(TEXT("linked snapshot actors"), symlink(TCHAR_TO_UTF8(*ExternalDir), TCHAR_TO_UTF8(*SnapActors)), 0))
			{
				ON_SCOPE_EXIT { unlink(TCHAR_TO_UTF8(*SnapActors)); };
				ExpectRefused(TEXT("symlinked snapshot actors"), TEXT("file=Demo.umap|12\nfolder=ExternalActors|1|5\n"), TEXT("symbolic link"));
			}
#endif
		}
	}

	// A move that ran but never installed its redirects blocks relaunch; settled redirects do not.
	{
		const FString JobId = MakeJobId();
		const FString JobDir = GetJobDirectory(JobId);
		ON_SCOPE_EXIT { Files.DeleteDirectory(*JobDir, false, true); };
		FAssetMoverJob CheckJob;
		CheckJob.JobId = JobId;
		CheckJob.Source = TEXT("/Game/_AMR12Src");
		CheckJob.Destination = TEXT("/Game/_AMR12Dst");
		FAssetMoverReport Saved;
		Saved.Job = CheckJob;
		Saved.Status = TEXT("stopped");
		FAssetMoverStage MoveStage;
		MoveStage.Name = TEXT("Move");
		MoveStage.Status = TEXT("done");
		FAssetMoverStage RedirectStage;
		RedirectStage.Name = TEXT("Redirect");
		RedirectStage.Status = TEXT("stopped");
		Saved.Stages = { MoveStage, RedirectStage };
		TestTrue(TEXT("wrote stopped report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		FString Reason;
		TestTrue(TEXT("a moved pack without redirects blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch(&Reason));
		TestTrue(TEXT("reason mentions the redirects"), Reason.Contains(TEXT("redirects")));
		Saved.Stages[1].Status = TEXT("done");
		TestTrue(TEXT("wrote settled report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestFalse(TEXT("installed redirects do not block relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());

		// A replacement whose old destination was cleared but whose new pack was never installed also blocks relaunch.
		FAssetMoverStage ClearStage;
		ClearStage.Name = TEXT("ClearDestination");
		ClearStage.Status = TEXT("done");
		Saved.Stages = { ClearStage, MoveStage, RedirectStage };
		Saved.Stages[1].Status = TEXT("pending");
		Saved.Stages[2].Status = TEXT("pending");
		TestTrue(TEXT("wrote cleared-not-installed report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestTrue(TEXT("wrote clear-started marker"), FFileHelper::SaveStringToFile(JobId, *(JobDir / TEXT("clear-started.txt"))));
		TestTrue(TEXT("a cleared destination without the replacement blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch(&Reason));
		TestTrue(TEXT("reason mentions the replacement"), Reason.Contains(TEXT("replacement")));
		Saved.Stages[0].Status = TEXT("failed");
		TestTrue(TEXT("wrote failed-clear report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestTrue(TEXT("a failed partial clear blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
		// A clear that refused before deleting anything never wrote the marker and must not block relaunch for later jobs. The
		// current code records StartedUtc when the stage begins; a failed clear without it and without the marker comes from v0.1.0
		// and may already have deleted files, so it still blocks.
		Files.Delete(*(JobDir / TEXT("clear-started.txt")), false, true, true);
		TestTrue(TEXT("a legacy failed clear without the marker still blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
		Saved.Stages[0].StartedUtc = FDateTime::UtcNow().ToIso8601();
		TestTrue(TEXT("wrote refused-clear report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestFalse(TEXT("a clear that refused before deleting does not block relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
		Saved.Stages[0].Status = TEXT("skipped");
		TestTrue(TEXT("wrote skipped-clear report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestFalse(TEXT("a skipped clear does not block relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());

		// A job from before the clear-started marker: the clear finished, then a stop landed before Move.
		Saved.Stages[0].Status = TEXT("done");
		Saved.Stages[1].Status = TEXT("stopped");
		Saved.Stages[1].Detail = StoppedBeforeStartDetail;
		TestTrue(TEXT("wrote legacy cleared-then-stopped report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestTrue(TEXT("a finished clear without the marker and a stopped move blocks relaunch"),
			FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch(&Reason));
		TestTrue(TEXT("legacy clear reason mentions the replacement"), Reason.Contains(TEXT("replacement")));
		// The same report, but the clear had nothing to delete.
		Saved.Warnings.Add(FString::Printf(TEXT("Replace was requested but %s does not exist; nothing will be replaced."), *CheckJob.Destination));
		TestTrue(TEXT("wrote nothing-to-replace report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestFalse(TEXT("a clear that had nothing to replace does not block relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch());
		// v0.1.0 also marked a crashed Move "stopped" when a stop landed on resume, so a stopped Move without the
		// stopped-before-it-began mark may have moved the pack and its missing redirects block relaunch.
		Saved.Stages[1].Detail = TEXT("Stopped by request before \"Move files\". Resume to carry on from here.");
		TestTrue(TEXT("wrote v0.1.0 stopped-move report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		Reason.Reset();
		TestTrue(TEXT("a v0.1.0 stopped move without redirects blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch(&Reason));
		TestTrue(TEXT("v0.1.0 stopped move reason mentions the redirects"), Reason.Contains(TEXT("redirects")));
		Saved.Stages[1].Detail = StoppedBeforeStartDetail;
		Saved.Warnings.Reset();
		// The marker survives but report.json is gone: the old destination may be deleted and nothing says otherwise.
		TestTrue(TEXT("wrote clear-started marker again"), FFileHelper::SaveStringToFile(JobId, *(JobDir / TEXT("clear-started.txt"))));
		TestTrue(TEXT("deleted the report"), Files.Delete(*(JobDir / TEXT("report.json")), false, true, true));
		Reason.Reset();
		TestTrue(TEXT("a clear marker without a readable report blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch(&Reason));
		TestTrue(TEXT("reason names the job"), Reason.Contains(JobId));

		// Resume must not create a fresh report and rebuild the backup from an already cleared destination.
		AddExpectedError(TEXT("is missing or unreadable. Restore it before resuming"), EAutomationExpectedErrorFlags::Contains, 1);
		FAssetMoverPipeline Resume(CheckJob, FAssetMoverRunOptions());
		TestEqual(TEXT("a lost checkpoint stops resume"), Resume.Run(), 1);
		TestFalse(TEXT("no new report replaces the lost checkpoint"), Files.FileExists(*(JobDir / TEXT("report.json"))));
		TestFalse(TEXT("no new stage was started"), Files.FileExists(*(JobDir / TEXT("progress.json"))));

		TestTrue(TEXT("removed the clear marker"), Files.Delete(*(JobDir / TEXT("clear-started.txt"))));
		TestTrue(TEXT("wrote move marker"), WriteTextAtomically(JobDir / TEXT("move-started.txt"), JobId));
		TestTrue(TEXT("a move without a readable report blocks relaunch"), FAssetMoverPipeline(CheckJob, FAssetMoverRunOptions()).IsUnsafeToRelaunch(&Reason));
		TestTrue(TEXT("move reason names the missing report"), Reason.Contains(JobId) && Reason.Contains(TEXT("report.json")));
	}

	// OS metadata files in a folder are not counted by snapshot inventories.
	{
		const FString Root = FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / MakeJobId();
		ON_SCOPE_EXIT { Files.DeleteDirectory(*Root, false, true); };
		TestTrue(TEXT("wrote real file"), FFileHelper::SaveStringToFile(TEXT("12345"), *(Root / TEXT("Sub/A.uasset"))));
		TestTrue(TEXT("wrote .DS_Store"), FFileHelper::SaveStringToFile(TEXT("meta"), *(Root / TEXT("Sub/.DS_Store"))));
		TestTrue(TEXT("wrote desktop.ini"), FFileHelper::SaveStringToFile(TEXT("meta"), *(Root / TEXT("desktop.ini"))));
		const FDirStats Stats = GetNonMetadataDirStats(Root);
		TestEqual(TEXT("only the real file is counted"), Stats.Files, 1);
		TestEqual(TEXT("only the real file's bytes are counted"), Stats.Bytes, static_cast<int64>(5));
	}

	// An unfinished rollback blocks overlapping moves, including through actor folders, and an unreadable report is assumed to overlap.
	{
		const FString JobId = MakeJobId();
		const FString JobDir = GetJobDirectory(JobId);
		ON_SCOPE_EXIT { Files.DeleteDirectory(*JobDir, false, true); };
		FAssetMoverReport Saved;
		Saved.Job.JobId = JobId;
		Saved.Job.Source = TEXT("/Game/_AMR12A/Pack");
		Saved.Job.Destination = TEXT("/Game/_AMR12A/Moved");
		Saved.Status = TEXT("failed");
		TestTrue(TEXT("wrote report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestTrue(TEXT("wrote rollback marker"), FFileHelper::SaveStringToFile(JobId, *(JobDir / TEXT("rollback/started.txt"))));
		TestEqual(TEXT("overlapping content path finds the job"), FindInterruptedRollbackOverlap(TEXT("/Game/_AMR12A/Moved/Sub"), TEXT("/Game/_AMR12B/X"), FString()), JobId);
		TestEqual(TEXT("overlapping actor folder finds the job"),
			FindInterruptedRollbackOverlap(GetExternalActorsPath(TEXT("/Game/_AMR12A/Moved")), TEXT("/Game/_AMR12B/X"), FString()), JobId);
		TestTrue(TEXT("unrelated folders do not overlap"), FindInterruptedRollbackOverlap(TEXT("/Game/_AMR12C"), TEXT("/Game/_AMR12D"), FString()).IsEmpty());
		TestTrue(TEXT("the job itself is excluded"), FindInterruptedRollbackOverlap(TEXT("/Game/_AMR12A/Moved"), TEXT("/Game/_AMR12B/X"), JobId).IsEmpty());
		Saved.Status = TEXT("rolled_back");
		TestTrue(TEXT("wrote rolled_back report"), SaveJson(Saved, JobDir / TEXT("report.json")));
		TestTrue(TEXT("a finished rollback does not block"), FindInterruptedRollbackOverlap(TEXT("/Game/_AMR12A/Moved"), TEXT("/Game/_AMR12B/X"), FString()).IsEmpty());
		TestTrue(TEXT("deleted report"), Files.Delete(*(JobDir / TEXT("report.json")), false, true, true));
		TestEqual(TEXT("an unreadable report is assumed to overlap"), FindInterruptedRollbackOverlap(TEXT("/Game/_AMR12C"), TEXT("/Game/_AMR12D"), FString()), JobId);
	}

	// Removing a parent map's snapshot copes with what nested maps left behind.
	{
		const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / MakeJobId());
		ON_SCOPE_EXIT { Files.DeleteDirectory(*Root, false, true); };
		const FString SnapshotsRoot = Root / TEXT("snapshots");
		const FString ParentSnapshot = SnapshotsRoot / TEXT("Maps/A");
		FString RemoveError;
		// Empty folders and a half-written marker temp file from an interrupted run do not block the next snapshot.
		TestTrue(TEXT("created leftover folder"), Files.MakeDirectory(*(ParentSnapshot / TEXT("Sub/C")), true));
		TestTrue(TEXT("wrote marker temp file"), FFileHelper::SaveStringToFile(TEXT("x"), *(ParentSnapshot / TEXT("complete.txt.tmp-1234"))));
		TestTrue(TEXT("wrote parent files"), FFileHelper::SaveStringToFile(TEXT("m"), *(ParentSnapshot / TEXT("MapFiles/A.umap"))));
		TestTrue(TEXT("removed a snapshot with empty nested leftovers"), RemoveMapSnapshot(ParentSnapshot, SnapshotsRoot, RemoveError));
		TestFalse(TEXT("snapshot folder is gone"), Files.DirectoryExists(*ParentSnapshot));
		// A nested map's own snapshot stays.
		TestTrue(TEXT("wrote nested map snapshot"), FFileHelper::SaveStringToFile(TEXT("n"), *(ParentSnapshot / TEXT("Sub/C/complete.txt"))));
		TestTrue(TEXT("wrote parent files again"), FFileHelper::SaveStringToFile(TEXT("m"), *(ParentSnapshot / TEXT("MapFiles/A.umap"))));
		TestTrue(TEXT("removed the parent but kept the nested snapshot"), RemoveMapSnapshot(ParentSnapshot, SnapshotsRoot, RemoveError));
		TestTrue(TEXT("nested snapshot survives"), Files.FileExists(*(ParentSnapshot / TEXT("Sub/C/complete.txt"))));
		TestFalse(TEXT("parent map files are gone"), Files.DirectoryExists(*(ParentSnapshot / TEXT("MapFiles"))));
		// A stray file that is not a snapshot is reported rather than ignored.
		TestTrue(TEXT("wrote stray file"), FFileHelper::SaveStringToFile(TEXT("s"), *(SnapshotsRoot / TEXT("Maps/B/stray.txt"))));
		TestFalse(TEXT("a stray file is reported"), RemoveMapSnapshot(SnapshotsRoot / TEXT("Maps/B"), SnapshotsRoot, RemoveError));
		TestTrue(TEXT("stray file is kept"), Files.FileExists(*(SnapshotsRoot / TEXT("Maps/B/stray.txt"))));
		// OS metadata in a leftover empty folder (Finder's .DS_Store) is not a stray file.
		const FString MetadataSnapshot = SnapshotsRoot / TEXT("Maps/M");
		TestTrue(TEXT("wrote metadata snapshot map"), FFileHelper::SaveStringToFile(TEXT("m"), *(MetadataSnapshot / TEXT("MapFiles/M.umap"))));
		TestTrue(TEXT("wrote nested .DS_Store"), FFileHelper::SaveStringToFile(TEXT("meta"), *(MetadataSnapshot / TEXT("Sub/Deeper/.DS_Store"))));
		TestTrue(TEXT("a snapshot whose leftovers are only OS metadata is removed"), RemoveMapSnapshot(MetadataSnapshot, SnapshotsRoot, RemoveError));
		TestFalse(TEXT("metadata-only snapshot folder is gone"), Files.DirectoryExists(*MetadataSnapshot));
	}

	// Names nested by content path overlap; unrelated ones do not.
	TestTrue(TEXT("nested content paths overlap"), ContentPathsOverlap(TEXT("/Game/_AMR13/A"), TEXT("/Game/_AMR13/A/B")));
	TestFalse(TEXT("sibling content paths do not overlap"), ContentPathsOverlap(TEXT("/Game/_AMR13/A"), TEXT("/Game/_AMR13/AB")));
	TestFalse(TEXT("a mount with no plugin cannot share a folder with project content"), ContentPathsOverlap(TEXT("/NoSuchMountR14/A"), TEXT("/Game/_AMR13/A"), true));
	TestFalse(TEXT("a mount that is not loaded is not compared"), ContentPathsOverlap(TEXT("/NoSuchMountR14/A"), TEXT("/Game/_AMR13/A")));

	// Redirect lines are read like UE reads them: MatchWildcard follows FCString::ToBool.
	{
		FString Out;
		FString Error;
		const FString Present = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=1)\n");
		TestTrue(TEXT("MatchWildcard=1 is a working redirect"),
			AssetMover::AddRedirectToIniText(Present, TEXT("/Game/Pack"), TEXT("/Game/Moved"), Out, Error) == ERedirectEdit::AlreadyPresent);
		const FString Spaced = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard= \"1\")\n");
		TestTrue(TEXT("a spaced, quoted MatchWildcard is not a working redirect"),
			AssetMover::AddRedirectToIniText(Spaced, TEXT("/Game/Pack"), TEXT("/Game/Moved"), Out, Error) == ERedirectEdit::Added);
		for (const TCHAR* Working : { TEXT("MatchWildcard=\"true\""), TEXT("MatchWildcard= true"), TEXT("matchwildcard=True") })
		{
			const FString Line = FString::Printf(TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",%s)\n"), Working);
			TestTrue(*FString::Printf(TEXT("%s is a working redirect"), Working),
				AssetMover::AddRedirectToIniText(Line, TEXT("/Game/Pack"), TEXT("/Game/Moved"), Out, Error) == ERedirectEdit::AlreadyPresent);
		}
		const FString Typo = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",bMatchWildcard=1)\n");
		TestTrue(TEXT("a key that only ends in MatchWildcard is not a working redirect"),
			AssetMover::AddRedirectToIniText(Typo, TEXT("/Game/Pack"), TEXT("/Game/Moved"), Out, Error) == ERedirectEdit::Added);
		const FString Substring = TEXT("[CoreRedirects]\n+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Other/\",MatchSubstring=true)\n");
		TestTrue(TEXT("a prefix line to another target still conflicts"),
			AssetMover::AddRedirectToIniText(Substring, TEXT("/Game/Pack"), TEXT("/Game/Moved"), Out, Error) == ERedirectEdit::Conflict);
	}

	// A bare config assignment of PackageRedirects is not something this test can fake without a config layer,
	// but redirect removals must match both ends of the redirect.
#if PLATFORM_UNIX || PLATFORM_MAC
	{
		const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / MakeJobId());
		const FString ExternalDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / (MakeJobId() + TEXT("-ext")));
		ON_SCOPE_EXIT
		{
			Files.DeleteDirectory(*Root, false, true);
			Files.DeleteDirectory(*ExternalDir, false, true);
		};
		TestTrue(TEXT("wrote real backup file"), FFileHelper::SaveStringToFile(TEXT("data"), *(Root / TEXT("Replaced/ExternalActors/Actor.bin"))));
		TestFalse(TEXT("plain folders contain no links"), HasLinkedPathComponent(Root / TEXT("Replaced/ExternalActors"), Root));
		TestTrue(TEXT("a path outside StopAt cannot be vouched for"), HasLinkedPathComponent(ExternalDir, Root));

		// Swap Replaced for a link to an external archive: a path below it must be reported as linked.
		TestTrue(TEXT("wrote external archive file"), FFileHelper::SaveStringToFile(TEXT("data"), *(ExternalDir / TEXT("ExternalActors/Actor.bin"))));
		const FString LinkedBackup = Root / TEXT("Linked");
		Files.MakeDirectory(*LinkedBackup, true);
		const FString ReplacedLink = LinkedBackup / TEXT("Replaced");
		if (TestEqual(TEXT("created Replaced symlink"), symlink(TCHAR_TO_UTF8(*ExternalDir), TCHAR_TO_UTF8(*ReplacedLink)), 0))
		{
			ON_SCOPE_EXIT { unlink(TCHAR_TO_UTF8(*ReplacedLink)); };
			TestTrue(TEXT("a path below a symlinked parent is reported as linked"),
				HasLinkedPathComponent(LinkedBackup / TEXT("Replaced/ExternalActors"), LinkedBackup));

		}

		// HaveIdenticalSubsetFiles must not accept a backup copy that is itself a link to identical files.
		const FString LiveDir = Root / TEXT("Live");
		TestTrue(TEXT("wrote live file"), FFileHelper::SaveStringToFile(TEXT("data"), *(LiveDir / TEXT("Actor.bin"))));
		TestTrue(TEXT("real backup copy verifies"), HaveIdenticalSubsetFiles(LiveDir, Root / TEXT("Replaced/ExternalActors")));
		const FString SupersetLink = LinkedBackup / TEXT("Superset");
		if (TestEqual(TEXT("created superset symlink"), symlink(TCHAR_TO_UTF8(*(ExternalDir / TEXT("ExternalActors"))), TCHAR_TO_UTF8(*SupersetLink)), 0))
		{
			ON_SCOPE_EXIT { unlink(TCHAR_TO_UTF8(*SupersetLink)); };
			TestFalse(TEXT("backup copy behind a symlink does not verify"), HaveIdenticalSubsetFiles(LiveDir, SupersetLink));
		}
	}
#endif
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverBackupClaimAndSnapshotHashesTest,
	"AssetMover.Safety.BackupClaimAndSnapshotHashes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverBackupClaimAndSnapshotHashesTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString Project = CanonicalProjectPath(GetProjectFileFull());
	const FString OtherProject = Project + TEXT("-other");

	// A backup folder is written into only by the job and project that claimed it.
	{
		const FString Base = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / (MakeJobId() + TEXT("-claim")));
		ON_SCOPE_EXIT { Files.DeleteDirectory(*Base, false, true); };
		FString Error;
		const FString JobId = MakeJobId();
		const FString Fresh = Base / JobId;
		TestTrue(TEXT("a fresh backup folder is claimed"), ClaimBackupFolder(Fresh, JobId, Project, Error));
		TestTrue(TEXT("the claim writes the marker"), Files.FileExists(*(Fresh / TEXT("asset-mover-backup.txt"))));
		TestTrue(TEXT("the same job and project may claim it again"), ClaimBackupFolder(Fresh, JobId, Project, Error));
		TestTrue(TEXT("wrote a backup file"), FFileHelper::SaveStringToFile(TEXT("data"), *(Fresh / TEXT("Source/A.uasset"))));
		TestTrue(TEXT("a resumed job still owns its filled folder"), ClaimBackupFolder(Fresh, JobId, Project, Error));
		TestFalse(TEXT("another project is refused"), ClaimBackupFolder(Fresh, JobId, OtherProject, Error));
		TestTrue(TEXT("the refusal names the owner"), Error.Contains(TEXT("belongs to job")));
		TestFalse(TEXT("another job id is refused"), ClaimBackupFolder(Fresh, MakeJobId() + TEXT("x"), Project, Error));
		TestTrue(TEXT("refused claims leave the backup alone"), Files.FileExists(*(Fresh / TEXT("Source/A.uasset"))));

		// A v0.1.0 backup has the same layout but no marker; it may be another project's only rollback copy.
		const FString Legacy = Base / TEXT("legacy-job");
		TestTrue(TEXT("wrote legacy backup file"), FFileHelper::SaveStringToFile(TEXT("data"), *(Legacy / TEXT("Source/A.uasset"))));
		TestFalse(TEXT("an unmarked folder holding Source is refused"), ClaimBackupFolder(Legacy, TEXT("legacy-job"), Project, Error));
		TestTrue(TEXT("the refusal says it is not a backup of this job"), Error.Contains(TEXT("not an Asset Mover backup of this job")));
		TestFalse(TEXT("no marker was written into the legacy backup"), Files.FileExists(*(Legacy / TEXT("asset-mover-backup.txt"))));
		TestTrue(TEXT("the legacy backup is untouched"), Files.FileExists(*(Legacy / TEXT("Source/A.uasset"))));
		// The job's own backup interrupted under a version that wrote no marker is claimed when the caller vouches for it.
		TestTrue(TEXT("the job's own unmarked backup is claimed when adopted"), ClaimBackupFolder(Legacy, TEXT("legacy-job"), Project, Error, true));
		TestTrue(TEXT("adopting writes the marker"), Files.FileExists(*(Legacy / TEXT("asset-mover-backup.txt"))));
		TestFalse(TEXT("an adopted folder still refuses another project"), ClaimBackupFolder(Legacy, TEXT("legacy-job"), OtherProject, Error, true));
		Files.Delete(*(Legacy / TEXT("asset-mover-backup.txt")), false, true, true);

		// OS metadata and a half-written marker temp file do not make a folder foreign.
		const FString MetadataOnly = Base / TEXT("meta-job");
		TestTrue(TEXT("wrote .DS_Store"), FFileHelper::SaveStringToFile(TEXT("meta"), *(MetadataOnly / TEXT(".DS_Store"))));
		TestTrue(TEXT("wrote stray marker temp"), FFileHelper::SaveStringToFile(TEXT("half"), *(MetadataOnly / TEXT("asset-mover-backup.txt.tmp-1234"))));
		TestTrue(TEXT("a folder with only OS metadata and a stray temp file is claimed"), ClaimBackupFolder(MetadataOnly, TEXT("meta-job"), Project, Error));
		TestFalse(TEXT("the stray temp file was removed"), Files.FileExists(*(MetadataOnly / TEXT("asset-mover-backup.txt.tmp-1234"))));

		// An empty marker names no owner.
		const FString EmptyMarker = Base / TEXT("empty-job");
		TestTrue(TEXT("wrote empty marker"), FFileHelper::SaveStringToFile(FString(), *(EmptyMarker / TEXT("asset-mover-backup.txt"))));
		TestFalse(TEXT("an empty marker is refused"), ClaimBackupFolder(EmptyMarker, TEXT("empty-job"), Project, Error));
		TestTrue(TEXT("the refusal says to delete it by hand"), Error.Contains(TEXT("by hand")));

#if PLATFORM_UNIX || PLATFORM_MAC
		const FString LinkTarget = Base / TEXT("link-target");
		TestTrue(TEXT("created link target"), Files.MakeDirectory(*LinkTarget, true));
		const FString LinkedRoot = Base / TEXT("linked-job");
		if (TestEqual(TEXT("created linked backup folder"), symlink(TCHAR_TO_UTF8(*LinkTarget), TCHAR_TO_UTF8(*LinkedRoot)), 0))
		{
			ON_SCOPE_EXIT { unlink(TCHAR_TO_UTF8(*LinkedRoot)); };
			TestFalse(TEXT("a linked backup folder is refused"), ClaimBackupFolder(LinkedRoot, TEXT("linked-job"), Project, Error));
			TestFalse(TEXT("nothing was written through the link"), Files.FileExists(*(LinkTarget / TEXT("asset-mover-backup.txt"))));
		}
#endif
	}

	// Content folders the editor would scan, mounted or not, cannot hold backups.
	{
		TestTrue(TEXT("the project Content folder is a content root"), IsInsideAnyContentRoot(FPaths::ProjectContentDir() / TEXT("_AMBackups")));
		TestFalse(TEXT("Saved is not a content root"), IsInsideAnyContentRoot(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups")));
		for (const TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetDiscoveredPlugins())
		{
			if (!Plugin->IsEnabled() && Plugin->CanContainContent())
			{
				TestTrue(*FString::Printf(TEXT("the Content folder of disabled plugin %s is a content root"), *Plugin->GetName()),
					IsInsideAnyContentRoot(Plugin->GetContentDir() / TEXT("_AMBackups")));
				break;
			}
		}
	}

	// Map snapshot markers: sizes and (when recorded) MD5 hashes.
	{
		const FString SnapshotDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / (MakeJobId() + TEXT("-inventory")));
		ON_SCOPE_EXIT { Files.DeleteDirectory(*SnapshotDir, false, true); };
		const FString MapFile = SnapshotDir / TEXT("MapFiles/Demo.umap");
		TestTrue(TEXT("wrote snapshot map"), FFileHelper::SaveStringToFile(TEXT("snapshot-map"), *MapFile));
		TestTrue(TEXT("wrote snapshot actor"), FFileHelper::SaveStringToFile(TEXT("actor"), *(SnapshotDir / TEXT("ExternalActors/A.uasset"))));
		const FString Hash = LexToString(FMD5Hash::HashFile(*MapFile));
		const FString Header = TEXT("/Game/_AMR15/Demo\nbuiltdata=1\n");
		FString Error;
		TestTrue(TEXT("a matching hash is accepted"),
			VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("file=Demo.umap|12|%s\nfolder=ExternalActors|1|5\n"), *Hash), Error));
		TestTrue(TEXT("an upper-case hash is accepted"), VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("file=Demo.umap|12|%s\n"), *Hash.ToUpper()), Error));
		TestTrue(TEXT("a marker from before hashes is accepted"), VerifyMapSnapshotInventory(SnapshotDir, Header + TEXT("file=Demo.umap|12\n"), Error));
		TestFalse(TEXT("a 31-character hash is refused"), VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("file=Demo.umap|12|%s\n"), *Hash.Left(31)), Error));
		TestFalse(TEXT("a non-hex hash is refused"), VerifyMapSnapshotInventory(SnapshotDir, Header + TEXT("file=Demo.umap|12|gggggggggggggggggggggggggggggggg\n"), Error));
		TestFalse(TEXT("a fourth field is refused"), VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("file=Demo.umap|12|%s|1\n"), *Hash), Error));

		// Folder lines may carry an aggregate MD5 of the folder's files.
		const FString ActorFile = SnapshotDir / TEXT("ExternalActors/A.uasset");
		FString FolderHash;
		TestTrue(TEXT("hashed the snapshot actor folder"), ComputeSnapshotFolderHash(SnapshotDir / TEXT("ExternalActors"), FolderHash));
		const FString ExpectedListing = FString::Printf(TEXT("A.uasset|5|%s\n"), *LexToString(FMD5Hash::HashFile(*ActorFile)));
		const FTCHARToUTF8 ExpectedUtf8(*ExpectedListing);
		TestEqual(TEXT("the folder hash is the MD5 of the file listing"), FolderHash,
			FMD5::HashBytes(reinterpret_cast<const uint8*>(ExpectedUtf8.Get()), static_cast<uint64>(ExpectedUtf8.Length())));
		TestTrue(TEXT("a matching folder hash is accepted"),
			VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("file=Demo.umap|12|%s\nfolder=ExternalActors|1|5|%s\n"), *Hash, *FolderHash), Error));
		TestTrue(TEXT("an upper-case folder hash is accepted"),
			VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("folder=ExternalActors|1|5|%s\n"), *FolderHash.ToUpper()), Error));
		TestTrue(TEXT("a folder line from before the folder hash is accepted"), VerifyMapSnapshotInventory(SnapshotDir, Header + TEXT("folder=ExternalActors|1|5\n"), Error));
		TestFalse(TEXT("a 31-character folder hash is refused"),
			VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("folder=ExternalActors|1|5|%s\n"), *FolderHash.Left(31)), Error));
		TestFalse(TEXT("a non-hex folder hash is refused"), VerifyMapSnapshotInventory(SnapshotDir, Header + TEXT("folder=ExternalActors|1|5|gggggggggggggggggggggggggggggggg\n"), Error));
		TestFalse(TEXT("an empty folder hash field is refused"), VerifyMapSnapshotInventory(SnapshotDir, Header + TEXT("folder=ExternalActors|1|5|\n"), Error));
		TestFalse(TEXT("a fifth folder field is refused"),
			VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("folder=ExternalActors|1|5|%s|1\n"), *FolderHash), Error));
		TestTrue(TEXT("damaged the snapshot actor in place"), FFileHelper::SaveStringToFile(TEXT("actoX"), *ActorFile));
		TestFalse(TEXT("same-size actor damage is refused"),
			VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("folder=ExternalActors|1|5|%s\n"), *FolderHash), Error));
		TestTrue(TEXT("the actor refusal says the snapshot is damaged"), Error.Contains(TEXT("damaged")));
		TestTrue(TEXT("restored the snapshot actor"), FFileHelper::SaveStringToFile(TEXT("actor"), *ActorFile));

		// The listing leaves OS metadata out, uses forward slashes, and sorts by case-sensitive ordinal order.
		{
			const FString OrderDir = SnapshotDir / TEXT("Order");
			TestTrue(TEXT("wrote b/Z"), FFileHelper::SaveStringToFile(TEXT("zz"), *(OrderDir / TEXT("b/Z.uasset"))));
			TestTrue(TEXT("wrote a"), FFileHelper::SaveStringToFile(TEXT("a"), *(OrderDir / TEXT("a.uasset"))));
			TestTrue(TEXT("wrote B"), FFileHelper::SaveStringToFile(TEXT("B"), *(OrderDir / TEXT("B.uasset"))));
			TestTrue(TEXT("wrote .DS_Store"), FFileHelper::SaveStringToFile(TEXT("meta"), *(OrderDir / TEXT("b/.DS_Store"))));
			auto Line = [&OrderDir](const TCHAR* Relative)
			{
				const FString Path = OrderDir / Relative;
				return FString::Printf(TEXT("%s|%lld|%s\n"), Relative, IFileManager::Get().FileSize(*Path), *LexToString(FMD5Hash::HashFile(*Path)));
			};
			const FString OrderListing = Line(TEXT("B.uasset")) + Line(TEXT("a.uasset")) + Line(TEXT("b/Z.uasset"));
			const FTCHARToUTF8 OrderUtf8(*OrderListing);
			FString OrderHash;
			TestTrue(TEXT("hashed the ordering folder"), ComputeSnapshotFolderHash(OrderDir, OrderHash));
			TestEqual(TEXT("the listing is sorted and skips OS metadata"), OrderHash,
				FMD5::HashBytes(reinterpret_cast<const uint8*>(OrderUtf8.Get()), static_cast<uint64>(OrderUtf8.Length())));
			TestFalse(TEXT("a missing folder cannot be hashed"), ComputeSnapshotFolderHash(SnapshotDir / TEXT("NoSuchFolder"), OrderHash));
			Files.DeleteDirectory(*OrderDir, false, true);
		}
		TestTrue(TEXT("damaged the map in place"), FFileHelper::SaveStringToFile(TEXT("snapshot-maX"), *MapFile));
		TestFalse(TEXT("same-size damage is refused"), VerifyMapSnapshotInventory(SnapshotDir, Header + FString::Printf(TEXT("file=Demo.umap|12|%s\n"), *Hash), Error));
		TestTrue(TEXT("the refusal says the snapshot is damaged"), Error.Contains(TEXT("damaged")));
	}

	// After a crash part way through ClearDestination the destination is gone because the job deleted it, not because there was
	// nothing to replace.
	{
		const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
		FAssetMoverJob Job;
		Job.Source = TEXT("/Game/_AMR15Src_") + Tag;
		Job.Destination = TEXT("/Game/_AMR15Dst_") + Tag;
		Job.bReplaceExisting = true;
		Job.bBackup = true;
		FAssetMoverRunOptions RunOptions;
		RunOptions.bIgnoreRunningEditors = true;
		AddExpectedError(TEXT("does not exist"), EAutomationExpectedErrorFlags::Contains, 0);
		AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 0);
		auto WarnsNothingToReplace = [&](bool bClearStarted)
		{
			FAssetMoverJob RunJob = Job;
			RunJob.JobId = MakeJobId();
			const FString JobDir = GetJobDirectory(RunJob.JobId);
			ON_SCOPE_EXIT { Files.DeleteDirectory(*JobDir, false, true); };
			if (bClearStarted)
			{
				FAssetMoverReport Saved;
				Saved.Job = RunJob;
				Saved.Status = TEXT("running");
				TestTrue(TEXT("wrote interrupted replacement report"), SaveJson(Saved, JobDir / TEXT("report.json")));
				TestTrue(TEXT("wrote clear-started marker"), FFileHelper::SaveStringToFile(RunJob.JobId, *(JobDir / TEXT("clear-started.txt"))));
			}
			FAssetMoverPipeline Pipeline(RunJob, RunOptions);
			TestEqual(TEXT("preflight stops on the missing source"), Pipeline.Run(), 1);
			return Pipeline.GetReport().Warnings.ContainsByPredicate([](const FString& Warning) { return Warning.Contains(TEXT("nothing will be replaced")); });
		};
		TestTrue(TEXT("a missing destination without a started clear warns"), WarnsNothingToReplace(false));
		TestFalse(TEXT("a missing destination after a started clear does not warn"), WarnsNothingToReplace(true));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverStageStateTest,
	"AssetMover.Recovery.StageStateAndStops",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverStageStateTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();

	// Requests a stop once Preflight has passed, records what a running ClearDestination looked like, and can drop a file
	// into the destination once ClearDestination finished (so Move refuses instead of publishing the pack).
	class FStopAfterPreflightObserver : public IAssetMoverRunObserver
	{
	public:
		bool bPreflightDone = false;
		FString InjectAfterClear;
		bool bInjected = false;
		bool bSawClearRunning = false;
		FString RunningClearStartedUtc;
		FString RunningClearFinishedUtc;
		virtual void OnReport(const FAssetMoverReport& InReport) override
		{
			for (const FAssetMoverStage& Stage : InReport.Stages)
			{
				if (Stage.Name == TEXT("Preflight") && Stage.Status == TEXT("done"))
				{
					bPreflightDone = true;
				}
				if (Stage.Name == TEXT("ClearDestination") && Stage.Status == TEXT("running"))
				{
					bSawClearRunning = true;
					RunningClearStartedUtc = Stage.StartedUtc;
					RunningClearFinishedUtc = Stage.FinishedUtc;
				}
				if (!InjectAfterClear.IsEmpty() && !bInjected && Stage.Name == TEXT("ClearDestination") && Stage.Status == TEXT("done"))
				{
					bInjected = FFileHelper::SaveStringToFile(TEXT("late"), *InjectAfterClear);
				}
			}
		}
		virtual bool IsStopRequested() const override { return bPreflightDone; }
	};

	struct FScenario
	{
		FAssetMoverJob Job;
		FString JobDir;
		FString SourceDir;
		FString DestDir;
	};
	auto MakeScenario = [this](const TCHAR* Name, FScenario& Out) -> bool
	{
		const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
		Out.Job = FAssetMoverJob();
		Out.Job.JobId = MakeJobId();
		Out.Job.Source = FString::Printf(TEXT("/Game/_AMSS%sSrc_%s"), Name, *Tag);
		Out.Job.Destination = FString::Printf(TEXT("/Game/_AMSS%sDst_%s"), Name, *Tag);
		Out.JobDir = GetJobDirectory(Out.Job.JobId);
		if (!TestTrue(TEXT("mapped source dir"), ContentPathToDirectory(Out.Job.Source, Out.SourceDir))
			|| !TestTrue(TEXT("mapped dest dir"), ContentPathToDirectory(Out.Job.Destination, Out.DestDir)))
		{
			return false;
		}
		FAssetMoverInventory Inventory;
		Inventory.ContentFiles = 1;
		FAssetMoverPackage Package;
		Package.PackageName = Out.Job.Source + TEXT("/New");
		Inventory.Packages.Add(Package);
		return TestTrue(TEXT("saved inventory"), SaveJson(Inventory, Out.JobDir / TEXT("inventory.json")));
	};
	auto CleanUp = [&Files](const FScenario& Scenario)
	{
		for (const FString* Dir : { &Scenario.SourceDir, &Scenario.DestDir, &Scenario.JobDir })
		{
			if (!Dir->IsEmpty())
			{
				Files.DeleteDirectory(**Dir, false, true);
			}
		}
	};
	auto AddStage = [](FAssetMoverReport& Report, const TCHAR* Name, const TCHAR* Status, const FString& Detail = FString()) -> FAssetMoverStage&
	{
		FAssetMoverStage& Stage = Report.Stages.AddDefaulted_GetRef();
		Stage.Name = Name;
		Stage.Status = Status;
		Stage.Detail = Detail;
		return Stage;
	};
	auto FindStage = [](const FAssetMoverReport& Report, const TCHAR* Name)
	{
		return Report.Stages.FindByPredicate([Name](const FAssetMoverStage& Stage) { return Stage.Name == Name; });
	};
	FAssetMoverRunOptions Options;
	Options.bIgnoreRunningEditors = true;
	AddExpectedError(TEXT("Asset Mover job"), EAutomationExpectedErrorFlags::Contains, 0);
	const FString LegacyStopDetail = TEXT("Stopped by request before \"Move files\". Resume to carry on from here.");

	// A Move stopped before it began moved nothing: Preflight requires the source and the run carries on to the Move, which
	// is marked stopped before it began again.
	{
		FScenario Scenario;
		ON_SCOPE_EXIT { CleanUp(Scenario); };
		if (MakeScenario(TEXT("A"), Scenario))
		{
			TestTrue(TEXT("wrote source file"), FFileHelper::SaveStringToFile(TEXT("src"), *(Scenario.SourceDir / TEXT("New.bin"))));
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.ProjectFile = GetProjectFileFull();
			Saved.Status = TEXT("stopped");
			AddStage(Saved, TEXT("Backup"), TEXT("skipped"));
			AddStage(Saved, TEXT("ClearDestination"), TEXT("skipped"));
			AddStage(Saved, TEXT("Move"), TEXT("stopped"), StoppedBeforeStartDetail);
			TestTrue(TEXT("wrote never-started report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			FStopAfterPreflightObserver Observer;
			FAssetMoverPipeline Pipeline(Scenario.Job, Options, &Observer);
			TestEqual(TEXT("the run stops at the Move"), Pipeline.Run(), 1);
			const FAssetMoverStage* Preflight = FindStage(Pipeline.GetReport(), TEXT("Preflight"));
			TestTrue(TEXT("Preflight passed with the source in place"), Preflight && Preflight->Status == TEXT("done"));
			const FAssetMoverStage* Move = FindStage(Pipeline.GetReport(), TEXT("Move"));
			TestTrue(TEXT("the Move is still marked stopped before it began"), Move && Move->Status == TEXT("stopped") && Move->Detail == StoppedBeforeStartDetail);
			TestTrue(TEXT("such a Move never started"), Move && StageNeverStarted(*Move));
			TestTrue(TEXT("the source was not moved"), Files.FileExists(*(Scenario.SourceDir / TEXT("New.bin"))));
		}
	}

	// The same Move with its source gone: Preflight treats the source as required.
	{
		FScenario Scenario;
		ON_SCOPE_EXIT { CleanUp(Scenario); };
		if (MakeScenario(TEXT("B"), Scenario))
		{
			AddExpectedError(TEXT("does not exist"), EAutomationExpectedErrorFlags::Contains, 0);
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.ProjectFile = GetProjectFileFull();
			Saved.Status = TEXT("stopped");
			AddStage(Saved, TEXT("Backup"), TEXT("skipped"));
			AddStage(Saved, TEXT("ClearDestination"), TEXT("skipped"));
			AddStage(Saved, TEXT("Move"), TEXT("stopped"), StoppedBeforeStartDetail);
			TestTrue(TEXT("wrote never-started report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			FAssetMoverPipeline Pipeline(Scenario.Job, Options);
			TestEqual(TEXT("preflight refuses without the source"), Pipeline.Run(), 1);
			const FAssetMoverReport& Result = Pipeline.GetReport();
			const FAssetMoverStage* Preflight = FindStage(Result, TEXT("Preflight"));
			TestTrue(TEXT("Preflight failed"), Preflight && Preflight->Status == TEXT("failed"));
			TestTrue(TEXT("the refusal names the missing source"), Result.Errors.ContainsByPredicate([](const FString& Err) { return Err.Contains(TEXT("does not exist")); }));
		}
	}

	// A v0.1.0 report marks a Move "stopped" without saying it never began (that version also marked a crashed Move stopped
	// when a stop landed on resume). With the content folder already at the destination the resume carries on instead of
	// refusing because the source is gone, and the stop that lands on the Move keeps its old state.
	{
		FScenario Scenario;
		ON_SCOPE_EXIT { CleanUp(Scenario); };
		if (MakeScenario(TEXT("C"), Scenario))
		{
			TestTrue(TEXT("wrote moved destination file"), FFileHelper::SaveStringToFile(TEXT("src"), *(Scenario.DestDir / TEXT("New.bin"))));
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.Status = TEXT("stopped");
			AddStage(Saved, TEXT("Backup"), TEXT("skipped"));
			AddStage(Saved, TEXT("ClearDestination"), TEXT("skipped"));
			AddStage(Saved, TEXT("Move"), TEXT("stopped"), LegacyStopDetail);
			TestTrue(TEXT("wrote v0.1.0 stopped-move report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			TestFalse(TEXT("a v0.1.0 stopped Move counts as started"), StageNeverStarted(Saved.Stages.Last()));
			FStopAfterPreflightObserver Observer;
			FAssetMoverPipeline Pipeline(Scenario.Job, Options, &Observer);
			TestEqual(TEXT("the run stops at the Move"), Pipeline.Run(), 1);
			const FAssetMoverReport& Result = Pipeline.GetReport();
			const FAssetMoverStage* Preflight = FindStage(Result, TEXT("Preflight"));
			TestTrue(TEXT("Preflight passed with the pack already at the destination"), Preflight && Preflight->Status == TEXT("done"));
			TestFalse(TEXT("no missing-source refusal"), Result.Errors.ContainsByPredicate([](const FString& Err) { return Err.Contains(TEXT("does not exist")); }));
			const FAssetMoverStage* Move = FindStage(Result, TEXT("Move"));
			TestTrue(TEXT("the stop did not relabel the Move as never started"), Move && Move->Status == TEXT("stopped") && Move->Detail == LegacyStopDetail);
		}
	}

	// A ClearDestination that crashed part way (marker written, stage still "running") finishes even when a stop is requested,
	// and a resumed stage starts with a fresh StartedUtc and no stale FinishedUtc.
	{
		FScenario Scenario;
		FString ClearBackupDir;
		ON_SCOPE_EXIT
		{
			CleanUp(Scenario);
			if (!ClearBackupDir.IsEmpty())
			{
				Files.DeleteDirectory(*ClearBackupDir, false, true);
			}
		};
		if (MakeScenario(TEXT("D"), Scenario))
		{
			AddExpectedError(TEXT("Reconcile them by hand"), EAutomationExpectedErrorFlags::Contains, 0);
			Scenario.Job.bReplaceExisting = true;
			Scenario.Job.bBackup = true;
			ClearBackupDir = FPaths::ConvertRelativePathToFull(GetDefault<UAssetMoverSettings>()->GetBackupDirectory()) / Scenario.Job.JobId;
			TestTrue(TEXT("wrote source file"), FFileHelper::SaveStringToFile(TEXT("src"), *(Scenario.SourceDir / TEXT("New.bin"))));
			// B.bin was already deleted by the crashed clear; A.bin is still there.
			TestTrue(TEXT("wrote dest A"), FFileHelper::SaveStringToFile(TEXT("dest-a"), *(Scenario.DestDir / TEXT("A.bin"))));
			TestTrue(TEXT("wrote backup source"), FFileHelper::SaveStringToFile(TEXT("src"), *(ClearBackupDir / TEXT("Source/New.bin"))));
			TestTrue(TEXT("wrote backup A"), FFileHelper::SaveStringToFile(TEXT("dest-a"), *(ClearBackupDir / TEXT("Replaced/Content/A.bin"))));
			TestTrue(TEXT("wrote backup B"), FFileHelper::SaveStringToFile(TEXT("dest-b"), *(ClearBackupDir / TEXT("Replaced/Content/B.bin"))));
			TestTrue(TEXT("wrote clear-started marker"), FFileHelper::SaveStringToFile(Scenario.Job.JobId, *(Scenario.JobDir / TEXT("clear-started.txt"))));
			const FString StaleStartedUtc = TEXT("2000-01-01T00:00:00.000Z");
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.ProjectFile = GetProjectFileFull();
			Saved.Status = TEXT("running");
			Saved.BackupDir = ClearBackupDir;
			Saved.BackedUpSubdirs = { TEXT("Source"), TEXT("Replaced/Content") };
			AddStage(Saved, TEXT("Backup"), TEXT("done"));
			FAssetMoverStage& Clear = AddStage(Saved, TEXT("ClearDestination"), TEXT("running"));
			Clear.StartedUtc = StaleStartedUtc;
			Clear.FinishedUtc = TEXT("2000-01-01T00:00:01.000Z");
			TestTrue(TEXT("wrote crashed-clear report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));

			FStopAfterPreflightObserver Observer;
			Observer.InjectAfterClear = Scenario.DestDir / TEXT("Late.bin");
			FAssetMoverPipeline Pipeline(Scenario.Job, Options, &Observer);
			TestEqual(TEXT("the run ends at the Move"), Pipeline.Run(), 1);
			TestTrue(TEXT("the stop was requested before ClearDestination"), Observer.bPreflightDone);
			const FAssetMoverReport& Result = Pipeline.GetReport();
			const FAssetMoverStage* ClearResult = FindStage(Result, TEXT("ClearDestination"));
			TestTrue(TEXT("the resumed clear finished despite the stop"), ClearResult && ClearResult->Status == TEXT("done"));
			TestFalse(TEXT("the rest of the old destination was deleted"), Files.FileExists(*(Scenario.DestDir / TEXT("A.bin"))));
			const FAssetMoverStage* MoveResult = FindStage(Result, TEXT("Move"));
			TestTrue(TEXT("the Move ran (and refused the injected file) instead of stopping"), MoveResult && MoveResult->Status == TEXT("failed"));
			TestTrue(TEXT("the source is still in place"), Files.FileExists(*(Scenario.SourceDir / TEXT("New.bin"))));
			TestTrue(TEXT("saw the resumed clear running"), Observer.bSawClearRunning);
			TestTrue(TEXT("a running stage has a fresh StartedUtc"), Observer.RunningClearStartedUtc > StaleStartedUtc);
			TestTrue(TEXT("a running stage has no stale FinishedUtc"), Observer.RunningClearFinishedUtc.IsEmpty());
			TestTrue(TEXT("a finished stage has a FinishedUtc"), ClearResult && !ClearResult->FinishedUtc.IsEmpty() && ClearResult->FinishedUtc >= ClearResult->StartedUtc);
		}
	}

	// A backup folder the job may not claim is never recorded as this job's backup.
	{
		FScenario Scenario;
		FString ForeignBackup;
		ON_SCOPE_EXIT
		{
			CleanUp(Scenario);
			if (!ForeignBackup.IsEmpty())
			{
				Files.DeleteDirectory(*ForeignBackup, false, true);
			}
		};
		if (MakeScenario(TEXT("E"), Scenario))
		{
			AddExpectedError(TEXT("Backup verification failed"), EAutomationExpectedErrorFlags::Contains, 0);
			Scenario.Job.bBackup = true;
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.Status = TEXT("stopped");
			AddStage(Saved, TEXT("Preflight"), TEXT("done"));
			TestTrue(TEXT("wrote the checkpoint for the saved inventory"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			ForeignBackup = FPaths::ConvertRelativePathToFull(GetDefault<UAssetMoverSettings>()->GetBackupDirectory()) / Scenario.Job.JobId;
			const FString OtherProject = CanonicalProjectPath(GetProjectFileFull()) + TEXT("-other");
			TestTrue(TEXT("wrote foreign marker"), FFileHelper::SaveStringToFile(Scenario.Job.JobId + TEXT("\n") + OtherProject + TEXT("\n"), *(ForeignBackup / TEXT("asset-mover-backup.txt"))));
			TestTrue(TEXT("wrote foreign backup file"), FFileHelper::SaveStringToFile(TEXT("theirs"), *(ForeignBackup / TEXT("Source/Theirs.bin"))));
			TestTrue(TEXT("wrote source file"), FFileHelper::SaveStringToFile(TEXT("src"), *(Scenario.SourceDir / TEXT("New.bin"))));
			FAssetMoverPipeline Pipeline(Scenario.Job, Options);
			TestEqual(TEXT("the backup claim refuses"), Pipeline.Run(), 1);
			const FAssetMoverReport& Result = Pipeline.GetReport();
			const FAssetMoverStage* Backup = FindStage(Result, TEXT("Backup"));
			TestTrue(TEXT("the Backup stage failed"), Backup && Backup->Status == TEXT("failed"));
			TestTrue(TEXT("the refused folder is not recorded as this job's backup"), Result.BackupDir.IsEmpty() && Result.BackedUpSubdirs.IsEmpty());
			FAssetMoverReport OnDisk;
			TestTrue(TEXT("read the saved report"), LoadJson(OnDisk, Scenario.JobDir / TEXT("report.json")));
			TestTrue(TEXT("the saved report records no backup folder"), OnDisk.BackupDir.IsEmpty());
			FString OwnershipReason;
			TestFalse(TEXT("Cleanup would not offer to delete it"), IsBackupOwnedByCurrentProject(OnDisk, OwnershipReason));
			TestTrue(TEXT("the foreign backup is untouched"), Files.FileExists(*(ForeignBackup / TEXT("Source/Theirs.bin"))));
		}
	}

	// A v0.1.0 clear that failed part way (no StartedUtc, no marker) and refuses again on resume keeps counting as having
	// deleted files: the marker is written before StartedUtc is stamped, so relaunch stays blocked.
	{
		FScenario Scenario;
		FString ClearBackupDir;
		ON_SCOPE_EXIT
		{
			CleanUp(Scenario);
			if (!ClearBackupDir.IsEmpty())
			{
				Files.DeleteDirectory(*ClearBackupDir, false, true);
			}
		};
		if (MakeScenario(TEXT("F"), Scenario))
		{
			AddExpectedError(TEXT("\\[ClearDestination\\] failed"), EAutomationExpectedErrorFlags::Contains, 0);
			AddExpectedError(TEXT("were added or changed since the backup"), EAutomationExpectedErrorFlags::Contains, 0);
			Scenario.Job.bReplaceExisting = true;
			Scenario.Job.bBackup = true;
			ClearBackupDir = FPaths::ConvertRelativePathToFull(GetDefault<UAssetMoverSettings>()->GetBackupDirectory()) / Scenario.Job.JobId;
			TestTrue(TEXT("wrote source file"), FFileHelper::SaveStringToFile(TEXT("src"), *(Scenario.SourceDir / TEXT("New.bin"))));
			// The user saved into the half-deleted destination after v0.1.0 reopened the editor, so it no longer matches the backup.
			TestTrue(TEXT("wrote changed dest A"), FFileHelper::SaveStringToFile(TEXT("changed"), *(Scenario.DestDir / TEXT("A.bin"))));
			TestTrue(TEXT("wrote backup source"), FFileHelper::SaveStringToFile(TEXT("src"), *(ClearBackupDir / TEXT("Source/New.bin"))));
			TestTrue(TEXT("wrote backup A"), FFileHelper::SaveStringToFile(TEXT("dest-a"), *(ClearBackupDir / TEXT("Replaced/Content/A.bin"))));
			TestTrue(TEXT("wrote backup B"), FFileHelper::SaveStringToFile(TEXT("dest-b"), *(ClearBackupDir / TEXT("Replaced/Content/B.bin"))));
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.ProjectFile = GetProjectFileFull();
			Saved.Status = TEXT("failed");
			Saved.BackupDir = ClearBackupDir;
			Saved.BackedUpSubdirs = { TEXT("Source"), TEXT("Replaced/Content") };
			AddStage(Saved, TEXT("Backup"), TEXT("done"));
			AddStage(Saved, TEXT("ClearDestination"), TEXT("failed"), TEXT("Could not delete B.bin."));
			TestTrue(TEXT("wrote v0.1.0 failed-clear report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			TestTrue(TEXT("the v0.1.0 report counts as cleared"), HasClearedDestination(Scenario.JobDir, Saved));

			FAssetMoverPipeline Pipeline(Scenario.Job, Options);
			TestEqual(TEXT("the resumed clear refuses"), Pipeline.Run(), 1);
			const FAssetMoverStage* ClearResult = FindStage(Pipeline.GetReport(), TEXT("ClearDestination"));
			TestTrue(TEXT("the clear failed again"), ClearResult && ClearResult->Status == TEXT("failed") && !ClearResult->StartedUtc.IsEmpty());
			TestTrue(TEXT("the marker records that the old run may have deleted files"), Files.FileExists(*(Scenario.JobDir / TEXT("clear-started.txt"))));
			TestTrue(TEXT("still counts as cleared"), HasClearedDestination(Scenario.JobDir, Pipeline.GetReport()));
			FString Reason;
			TestTrue(TEXT("relaunch stays blocked"), FAssetMoverPipeline(Scenario.Job, FAssetMoverRunOptions()).IsUnsafeToRelaunch(&Reason));
			TestTrue(TEXT("the changed file was kept"), Files.FileExists(*(Scenario.DestDir / TEXT("A.bin"))));
		}
	}

	// A v0.1.0 clear marked stopped whose destination still holds every file the backup copied from it deleted nothing, so a stop
	// lands before it again instead of being ignored.
	{
		FScenario Scenario;
		FString ClearBackupDir;
		ON_SCOPE_EXIT
		{
			CleanUp(Scenario);
			if (!ClearBackupDir.IsEmpty())
			{
				Files.DeleteDirectory(*ClearBackupDir, false, true);
			}
		};
		if (MakeScenario(TEXT("F2"), Scenario))
		{
			Scenario.Job.bReplaceExisting = true;
			Scenario.Job.bBackup = true;
			ClearBackupDir = FPaths::ConvertRelativePathToFull(GetDefault<UAssetMoverSettings>()->GetBackupDirectory()) / Scenario.Job.JobId;
			TestTrue(TEXT("wrote source file"), FFileHelper::SaveStringToFile(TEXT("src"), *(Scenario.SourceDir / TEXT("New.bin"))));
			TestTrue(TEXT("wrote dest A"), FFileHelper::SaveStringToFile(TEXT("dest-a"), *(Scenario.DestDir / TEXT("A.bin"))));
			TestTrue(TEXT("wrote dest B"), FFileHelper::SaveStringToFile(TEXT("dest-b"), *(Scenario.DestDir / TEXT("B.bin"))));
			TestTrue(TEXT("wrote backup source"), FFileHelper::SaveStringToFile(TEXT("src"), *(ClearBackupDir / TEXT("Source/New.bin"))));
			TestTrue(TEXT("wrote backup A"), FFileHelper::SaveStringToFile(TEXT("dest-a"), *(ClearBackupDir / TEXT("Replaced/Content/A.bin"))));
			TestTrue(TEXT("wrote backup B"), FFileHelper::SaveStringToFile(TEXT("dest-b"), *(ClearBackupDir / TEXT("Replaced/Content/B.bin"))));
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.ProjectFile = GetProjectFileFull();
			Saved.Status = TEXT("stopped");
			Saved.BackupDir = ClearBackupDir;
			Saved.BackedUpSubdirs = { TEXT("Source"), TEXT("Replaced/Content") };
			AddStage(Saved, TEXT("Backup"), TEXT("done"));
			AddStage(Saved, TEXT("ClearDestination"), TEXT("stopped"));
			TestTrue(TEXT("wrote v0.1.0 stopped-clear report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			TestTrue(TEXT("the v0.1.0 report counts as possibly cleared"), HasClearedDestination(Scenario.JobDir, Saved));

			FStopAfterPreflightObserver Observer;
			FAssetMoverPipeline Pipeline(Scenario.Job, Options, &Observer);
			TestEqual(TEXT("the run stops"), Pipeline.Run(), 1);
			const FAssetMoverStage* ClearResult = FindStage(Pipeline.GetReport(), TEXT("ClearDestination"));
			TestTrue(TEXT("the stop landed before the clear"), ClearResult && ClearResult->StartedUtc.IsEmpty());
			TestTrue(TEXT("dest A is still there"), Files.FileExists(*(Scenario.DestDir / TEXT("A.bin"))));
			TestTrue(TEXT("dest B is still there"), Files.FileExists(*(Scenario.DestDir / TEXT("B.bin"))));
			TestFalse(TEXT("no clear marker was written"), Files.FileExists(*(Scenario.JobDir / TEXT("clear-started.txt"))));
			const FAssetMoverStage* MoveResult = FindStage(Pipeline.GetReport(), TEXT("Move"));
			TestTrue(TEXT("the move did not run"), !MoveResult || StageNeverStarted(*MoveResult));
		}
	}

	// A v0.1.0 "stopped" Move (which usually never ran) is still refused while another job's rollback over the same folders is
	// unfinished, so the resume cannot carry away files that rollback restored.
	{
		FScenario Scenario;
		const FString OtherJobDir = GetJobDirectory(MakeJobId());
		ON_SCOPE_EXIT
		{
			CleanUp(Scenario);
			Files.DeleteDirectory(*OtherJobDir, false, true);
		};
		if (MakeScenario(TEXT("G"), Scenario))
		{
			AddExpectedError(TEXT("did not finish"), EAutomationExpectedErrorFlags::Contains, 0);
			TestTrue(TEXT("wrote source file"), FFileHelper::SaveStringToFile(TEXT("src"), *(Scenario.SourceDir / TEXT("New.bin"))));
			FAssetMoverReport OtherReport;
			OtherReport.Job.JobId = FPaths::GetCleanFilename(OtherJobDir);
			OtherReport.Job.Source = Scenario.Job.Source + TEXT("/Older");
			OtherReport.Job.Destination = TEXT("/Game/_AMSSGOther_") + OtherReport.Job.JobId.Right(8);
			OtherReport.Status = TEXT("failed");
			TestTrue(TEXT("wrote other report"), SaveJson(OtherReport, OtherJobDir / TEXT("report.json")));
			TestTrue(TEXT("wrote other rollback marker"), FFileHelper::SaveStringToFile(OtherReport.Job.JobId, *(OtherJobDir / TEXT("rollback/started.txt"))));
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.Status = TEXT("stopped");
			AddStage(Saved, TEXT("Backup"), TEXT("skipped"));
			AddStage(Saved, TEXT("ClearDestination"), TEXT("skipped"));
			AddStage(Saved, TEXT("Move"), TEXT("stopped"), LegacyStopDetail);
			TestTrue(TEXT("wrote v0.1.0 stopped-move report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			FAssetMoverPipeline Pipeline(Scenario.Job, Options);
			TestEqual(TEXT("preflight refuses"), Pipeline.Run(), 1);
			TestTrue(TEXT("the refusal names the unfinished rollback"), Pipeline.GetReport().Errors.ContainsByPredicate([](const FString& Err) { return Err.Contains(TEXT("did not finish")); }));
			TestTrue(TEXT("the source was not moved"), Files.FileExists(*(Scenario.SourceDir / TEXT("New.bin"))));
		}
	}

	// A job whose report is damaged but whose job.json names overlapping folders blocks a resume that would change them.
	{
		FScenario Scenario;
		const FString OtherJobDir = GetJobDirectory(MakeJobId());
		ON_SCOPE_EXIT
		{
			CleanUp(Scenario);
			Files.DeleteDirectory(*OtherJobDir, false, true);
		};
		if (MakeScenario(TEXT("H"), Scenario))
		{
			AddExpectedError(TEXT("cannot be read or names no folders"), EAutomationExpectedErrorFlags::Contains, 0);
			TestTrue(TEXT("wrote source file"), FFileHelper::SaveStringToFile(TEXT("src"), *(Scenario.SourceDir / TEXT("New.bin"))));
			FAssetMoverJob OtherJob;
			OtherJob.JobId = FPaths::GetCleanFilename(OtherJobDir);
			OtherJob.Source = TEXT("/Game/_AMSSHOther_") + OtherJob.JobId.Right(8);
			OtherJob.Destination = Scenario.Job.Source + TEXT("/Addon");
			TestTrue(TEXT("wrote other job.json"), SaveJson(OtherJob, OtherJobDir / TEXT("job.json")));
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.ProjectFile = GetProjectFileFull();
			Saved.Status = TEXT("stopped");
			AddStage(Saved, TEXT("Backup"), TEXT("done"));
			AddStage(Saved, TEXT("ClearDestination"), TEXT("skipped"));
			AddStage(Saved, TEXT("Move"), TEXT("stopped"), StoppedBeforeStartDetail);
			TestTrue(TEXT("wrote backed-up report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			// A job with job.json and no report.json never ran (for example a launch cancelled while the progress window opened).
			{
				FStopAfterPreflightObserver Observer;
				FAssetMoverPipeline NeverRanPipeline(Scenario.Job, Options, &Observer);
				TestEqual(TEXT("the run stops after Preflight"), NeverRanPipeline.Run(), 1);
				const FAssetMoverStage* Preflight = FindStage(NeverRanPipeline.GetReport(), TEXT("Preflight"));
				TestTrue(TEXT("a job that never ran does not block"), Preflight && Preflight->Status == TEXT("done"));
			}
			TestTrue(TEXT("rewrote backed-up report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			TestTrue(TEXT("wrote damaged other report"), FFileHelper::SaveStringToFile(TEXT("{ not json"), *(OtherJobDir / TEXT("report.json"))));
			FAssetMoverPipeline Pipeline(Scenario.Job, Options);
			TestEqual(TEXT("preflight refuses"), Pipeline.Run(), 1);
			TestTrue(TEXT("the refusal names the unreadable job"), Pipeline.GetReport().Errors.ContainsByPredicate([&OtherJob](const FString& Err)
			{
				return Err.Contains(OtherJob.JobId) && Err.Contains(TEXT("cannot be read"));
			}));
			// A job whose report.json is gone but whose folder holds what a run writes did run, and still blocks.
			TestTrue(TEXT("removed the other report"), Files.Delete(*(OtherJobDir / TEXT("report.json")), false, true, true));
			TestTrue(TEXT("wrote other progress"), FFileHelper::SaveStringToFile(TEXT("{}"), *(OtherJobDir / TEXT("progress.json"))));
			TestTrue(TEXT("rewrote backed-up report again"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			FAssetMoverPipeline LostReportPipeline(Scenario.Job, Options);
			TestEqual(TEXT("preflight refuses a job whose report is lost"), LostReportPipeline.Run(), 1);
			TestTrue(TEXT("the refusal names the job whose report is lost"), LostReportPipeline.GetReport().Errors.ContainsByPredicate([&OtherJob](const FString& Err)
			{
				return Err.Contains(OtherJob.JobId);
			}));
		}
	}

	// A rollback refuses a backup folder another job or project has claimed since, and refuses while another job's rollback over the
	// same folders is unfinished.
	{
		FScenario Scenario;
		FString RollbackBackupDir;
		const FString OtherJobDir = GetJobDirectory(MakeJobId());
		ON_SCOPE_EXIT
		{
			CleanUp(Scenario);
			Files.DeleteDirectory(*OtherJobDir, false, true);
			if (!RollbackBackupDir.IsEmpty())
			{
				Files.DeleteDirectory(*RollbackBackupDir, false, true);
			}
		};
		if (MakeScenario(TEXT("I"), Scenario))
		{
			AddExpectedError(TEXT("\\[Rollback\\] failed"), EAutomationExpectedErrorFlags::Contains, 0);
			AddExpectedError(TEXT("Rollback blocked"), EAutomationExpectedErrorFlags::Contains, 0);
			AddExpectedError(TEXT("did not finish"), EAutomationExpectedErrorFlags::Contains, 0);
			AddExpectedError(TEXT("now resolves to"), EAutomationExpectedErrorFlags::Contains, 0);
			Scenario.Job.bBackup = true;
			RollbackBackupDir = FPaths::ConvertRelativePathToFull(GetDefault<UAssetMoverSettings>()->GetBackupDirectory()) / Scenario.Job.JobId;
			TestTrue(TEXT("wrote moved file"), FFileHelper::SaveStringToFile(TEXT("src"), *(Scenario.DestDir / TEXT("New.bin"))));
			TestTrue(TEXT("wrote backup source"), FFileHelper::SaveStringToFile(TEXT("theirs"), *(RollbackBackupDir / TEXT("Source/New.bin"))));
			const FString Marker = RollbackBackupDir / TEXT("asset-mover-backup.txt");
			const FString ThisProject = CanonicalProjectPath(GetProjectFileFull());
			TestTrue(TEXT("wrote foreign marker"), FFileHelper::SaveStringToFile(Scenario.Job.JobId + TEXT("\n") + ThisProject + TEXT("-other\n"), *Marker));
			FAssetMoverReport Saved;
			Saved.Job = Scenario.Job;
			Saved.ProjectFile = GetProjectFileFull();
			Saved.Status = TEXT("succeeded");
			Saved.BackupDir = RollbackBackupDir;
			Saved.BackedUpSubdirs = { TEXT("Source") };
			AddStage(Saved, TEXT("Backup"), TEXT("done"));
			AddStage(Saved, TEXT("ClearDestination"), TEXT("skipped"));
			AddStage(Saved, TEXT("Move"), TEXT("done"));
			TestTrue(TEXT("wrote moved report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			FAssetMoverRunOptions RollbackOptions = Options;
			RollbackOptions.bRollback = true;
			// A job whose folder now resolves somewhere other than where it ran (a plugin or folder link pointed at another copy) is
			// not rolled back into that other copy.
			{
				FAssetMoverReport Elsewhere = Saved;
				Elsewhere.SourceDiskDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests/ElsewhereCheckout/Content/Pack"));
				TestTrue(TEXT("wrote report with another recorded folder"), SaveJson(Elsewhere, Scenario.JobDir / TEXT("report.json")));
				FAssetMoverPipeline Pipeline(Scenario.Job, RollbackOptions);
				TestEqual(TEXT("rollback refuses a folder that now resolves elsewhere"), Pipeline.Run(), 1);
				TestTrue(TEXT("the refusal says where the folder resolves now"), Pipeline.GetReport().Warnings.ContainsByPredicate([](const FString& Warning)
				{
					return Warning.Contains(TEXT("now resolves to"));
				}));
				FAssetMoverReport OnDisk;
				TestTrue(TEXT("read the saved report after the folder refusal"), LoadJson(OnDisk, Scenario.JobDir / TEXT("report.json")));
				TestEqual(TEXT("the recorded folder is kept"), OnDisk.SourceDiskDir, Elsewhere.SourceDiskDir);
				TestEqual(TEXT("the move keeps its status after the folder refusal"), OnDisk.Status, FString(TEXT("succeeded")));
				TestTrue(TEXT("rewrote moved report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			}
			{
				FAssetMoverPipeline Pipeline(Scenario.Job, RollbackOptions);
				TestEqual(TEXT("rollback refuses a foreign backup"), Pipeline.Run(), 1);
				TestTrue(TEXT("the refusal says the folder belongs to another job or project"), Pipeline.GetReport().Warnings.ContainsByPredicate([](const FString& Warning)
				{
					return Warning.Contains(TEXT("another job or project"));
				}));
				TestTrue(TEXT("the moved pack is untouched"), Files.FileExists(*(Scenario.DestDir / TEXT("New.bin"))));
				// A rollback refused before it changed anything leaves the move's own state, so History and Cleanup still see the move.
				FAssetMoverReport OnDisk;
				TestTrue(TEXT("read the saved report"), LoadJson(OnDisk, Scenario.JobDir / TEXT("report.json")));
				TestEqual(TEXT("the move keeps its status"), OnDisk.Status, FString(TEXT("succeeded")));
				TestTrue(TEXT("the saved report has no errors from the refused rollback"), OnDisk.Errors.IsEmpty());
				TestTrue(TEXT("a rollback refused without a progress window is left for the editor to show"),
					OnDisk.UnshownRollbackRefusal.Contains(TEXT("another job or project")));
				const FAssetMoverStage* RollbackStage = FindStage(OnDisk, TEXT("Rollback"));
				TestTrue(TEXT("the rollback stage is not marked as started"), !RollbackStage || RollbackStage->Status == TEXT("pending"));
				TestFalse(TEXT("the pre-rollback copy is removed once the attempt ends"), Files.FileExists(*(Scenario.JobDir / TEXT("rollback-before.json"))));
			}
			// A rollback attempt whose process ended during its checks left its "running" state in report.json; the next attempt
			// still saves back the move's own report, from the copy kept beside it.
			{
				FAssetMoverReport Crashed = Saved;
				Crashed.Status = TEXT("running");
				AddStage(Crashed, TEXT("Rollback"), TEXT("running"));
				TestTrue(TEXT("wrote crashed rollback report"), SaveJson(Crashed, Scenario.JobDir / TEXT("report.json")));
				TestTrue(TEXT("wrote pre-rollback copy"), SaveJson(Saved, Scenario.JobDir / TEXT("rollback-before.json")));
				FAssetMoverPipeline Pipeline(Scenario.Job, RollbackOptions);
				TestEqual(TEXT("the next attempt is refused too"), Pipeline.Run(), 1);
				FAssetMoverReport OnDisk;
				TestTrue(TEXT("read the report after the crashed attempt"), LoadJson(OnDisk, Scenario.JobDir / TEXT("report.json")));
				TestEqual(TEXT("the move's status comes back after a crashed attempt"), OnDisk.Status, FString(TEXT("succeeded")));
				TestTrue(TEXT("rewrote moved report after crash case"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			}

			TestTrue(TEXT("wrote own marker"), FFileHelper::SaveStringToFile(Scenario.Job.JobId + TEXT("\n") + ThisProject + TEXT("\n"), *Marker));
			FAssetMoverReport OtherReport;
			OtherReport.Job.JobId = FPaths::GetCleanFilename(OtherJobDir);
			OtherReport.Job.Source = TEXT("/Game/_AMSSIOther_") + OtherReport.Job.JobId.Right(8);
			OtherReport.Job.Destination = Scenario.Job.Destination + TEXT("/Addon");
			OtherReport.Status = TEXT("failed");
			TestTrue(TEXT("wrote other report"), SaveJson(OtherReport, OtherJobDir / TEXT("report.json")));
			TestTrue(TEXT("wrote other rollback marker"), FFileHelper::SaveStringToFile(OtherReport.Job.JobId, *(OtherJobDir / TEXT("rollback/started.txt"))));
			// This time the move itself had failed: a refused rollback keeps that failure and its errors as they were.
			Saved.Status = TEXT("failed");
			Saved.Errors = { TEXT("The earlier move failed here.") };
			TestTrue(TEXT("wrote failed-move report"), SaveJson(Saved, Scenario.JobDir / TEXT("report.json")));
			{
				FAssetMoverPipeline Pipeline(Scenario.Job, RollbackOptions);
				TestEqual(TEXT("rollback refuses while another overlapping rollback is unfinished"), Pipeline.Run(), 1);
				FAssetMoverReport OnDisk;
				TestTrue(TEXT("read the saved failed-move report"), LoadJson(OnDisk, Scenario.JobDir / TEXT("report.json")));
				TestEqual(TEXT("the failed move keeps its status"), OnDisk.Status, FString(TEXT("failed")));
				TestTrue(TEXT("the failed move keeps its own errors"), OnDisk.Errors.Num() == 1 && OnDisk.Errors[0] == TEXT("The earlier move failed here."));
				TestTrue(TEXT("the refusal names the unfinished rollback"), Pipeline.GetReport().Warnings.ContainsByPredicate([&OtherReport](const FString& Warning)
				{
					return Warning.Contains(TEXT("did not finish")) && Warning.Contains(OtherReport.Job.JobId);
				}));
				TestTrue(TEXT("the moved pack is still untouched"), Files.FileExists(*(Scenario.DestDir / TEXT("New.bin"))));
			}
		}
	}
	return true;
}

#endif
