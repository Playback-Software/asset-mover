#include "AssetMoverCore.h"
#include "AssetMoverPipeline.h"
#include "AssetMoverSettings.h"
#include "AssetMoverTypes.h"
#include "HAL/FileManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"

#if PLATFORM_UNIX || PLATFORM_MAC
#include <unistd.h>
#endif

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	/** Runs AddRedirectToIniText for /Game/Pack -> /Game/Moved on one [CoreRedirects] line. */
	AssetMover::ERedirectEdit SafetyAddPackRedirect(const FString& RedirectLine)
	{
		FString Out;
		FString Error;
		return AssetMover::AddRedirectToIniText(TEXT("[CoreRedirects]\n") + RedirectLine + TEXT("\n"), TEXT("/Game/Pack"), TEXT("/Game/Moved"), Out, Error);
	}

	/** A stage as the current code records it: StartedUtc set when it began (here the same as FinishedUtc). */
	FAssetMoverStage SafetyMakeStage(const TCHAR* Name, const TCHAR* Status, const TCHAR* FinishedUtc)
	{
		FAssetMoverStage Stage;
		Stage.Name = Name;
		Stage.Status = Status;
		Stage.FinishedUtc = FinishedUtc;
		Stage.StartedUtc = FinishedUtc;
		return Stage;
	}

	FAssetMoverReport SafetyMakeReport(const FString& JobId, const FString& Source, const FString& Destination, const TCHAR* StartedUtc,
		const TCHAR* MoveStatus, const TCHAR* MoveFinishedUtc)
	{
		FAssetMoverReport Report;
		Report.Job.JobId = JobId;
		Report.Job.Source = Source;
		Report.Job.Destination = Destination;
		Report.Status = TEXT("succeeded");
		Report.StartedUtc = StartedUtc;
		Report.UpdatedUtc = StartedUtc;
		Report.Stages.Add(SafetyMakeStage(TEXT("Backup"), TEXT("done"), StartedUtc));
		Report.Stages.Add(SafetyMakeStage(TEXT("ClearDestination"), TEXT("skipped"), StartedUtc));
		Report.Stages.Add(SafetyMakeStage(TEXT("Move"), MoveStatus, MoveFinishedUtc));
		return Report;
	}

	FAssetMoverStage* SafetyFindStage(FAssetMoverReport& Report, const TCHAR* Name)
	{
		return Report.Stages.FindByPredicate([Name](const FAssetMoverStage& Stage) { return Stage.Name == Name; });
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverEditorProjectAndRollbackOrderTest,
	"AssetMover.Safety.EditorProjectAndRollbackOrder",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverEditorProjectAndRollbackOrderTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();

	// Redirect names are read the way UE's ReadRedirectsFromIni reads them (FParse::Value): a quote must touch the '='.
	{
		TestTrue(TEXT("OldName= \"...\" keeps its quotes in UE, so the line is not a working redirect"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(OldName= \"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true)")) == ERedirectEdit::Added);
		TestTrue(TEXT("NewName= \"...\" keeps its quotes in UE, so the line is not a working redirect"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName= \"/Game/Moved/\",MatchWildcard=true)")) == ERedirectEdit::Added);
		TestTrue(TEXT("plain quoted names are a working redirect"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true)")) == ERedirectEdit::AlreadyPresent);
		TestTrue(TEXT("unquoted names are a working redirect"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(OldName=/Game/Pack/...,NewName=/Game/Moved/,MatchWildcard=true)")) == ERedirectEdit::AlreadyPresent);
		TestTrue(TEXT("UE skips spaces before an unquoted name"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(OldName= /Game/Pack/...,NewName= /Game/Moved/,MatchWildcard=true)")) == ERedirectEdit::AlreadyPresent);
		TestTrue(TEXT("spaces after the commas are fine"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\", NewName=\"/Game/Moved/\", MatchWildcard=true)")) == ERedirectEdit::AlreadyPresent);
		TestTrue(TEXT("a trailing // comment does not hide a working redirect"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true) // moved by hand")) == ERedirectEdit::AlreadyPresent);
		TestTrue(TEXT("a key that only ends in OldName is not read by UE"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(XOldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true)")) == ERedirectEdit::Added);
		TestTrue(TEXT("a Removed=true line is not a working rename"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true,Removed=true)")) == ERedirectEdit::Added);
		TestTrue(TEXT("a mis-quoted line to another target still conflicts"),
			SafetyAddPackRedirect(TEXT("+PackageRedirects=(OldName= \"/Game/Pack/...\",NewName=\"/Game/Other/\",MatchWildcard=true)")) == ERedirectEdit::Conflict);
	}

	// Which project a running editor has open is decided the way the engine decides it, including UE-CmdLineArgs.
	{
		const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / (TEXT("R15Cmd-") + FGuid::NewGuid().ToString(EGuidFormats::Digits)));
		const FString Ours = CanonicalProjectPath(Root / TEXT("Proj/Proj.uproject"));
		const FString OursSpaced = CanonicalProjectPath(Root / TEXT("Sp ace/Proj.uproject"));
		const FString OtherProject = Root / TEXT("Other/Other.uproject");
		const FString Cwd = Root / TEXT("Proj");
		auto Resolve = [&Cwd](const FString& Relative, FString& OutAbsolute) -> bool
		{
			OutAbsolute = Cwd / Relative;
			return true;
		};
		auto CannotResolve = [](const FString&, FString& OutAbsolute) -> bool
		{
			OutAbsolute.Reset();
			return false;
		};
		const FString Exe = TEXT("/opt/UE/Engine/Binaries/Linux/UnrealEditor");
		auto Targets = [&](const TArray<FString>& Args, const FString& Env, const FString& Project) -> bool
		{
			return DoesProcessCommandLineTargetProject(Args, Env, Project, Resolve);
		};

		TestTrue(TEXT("positional game name"), Targets({ Exe, TEXT("Proj") }, FString(), Ours));
		TestFalse(TEXT("positional game name of another project"), Targets({ Exe, TEXT("Other") }, FString(), Ours));
		TestTrue(TEXT("positional project file"), Targets({ Exe, Ours, TEXT("-log") }, FString(), Ours));
		TestTrue(TEXT("relative -project="), Targets({ Exe, TEXT("-project=Proj.uproject") }, FString(), Ours));
		TestTrue(TEXT("absolute -project="), Targets({ Exe, TEXT("-project=") + Ours }, FString(), Ours));
		TestFalse(TEXT("-project= naming a different project"), Targets({ Exe, TEXT("-project=") + OtherProject }, FString(), Ours));
		TestFalse(TEXT("-project= wins over a positional game name"), Targets({ Exe, TEXT("Proj"), TEXT("-project=") + OtherProject }, FString(), Ours));
		TestTrue(TEXT("no project named"), Targets({ Exe }, FString(), Ours));
		TestTrue(TEXT("only switches, no project named"), Targets({ Exe, TEXT("-log"), TEXT("-NoSplash") }, FString(), Ours));
		TestTrue(TEXT("an absolute folder is not a project the engine can open"), Targets({ Exe, Root / TEXT("Proj") }, FString(), Ours));
		TestTrue(TEXT("UE-CmdLineArgs -project= is read"), Targets({ Exe, TEXT("Other") }, TEXT("-project=") + Ours, Ours));
		TestFalse(TEXT("without UE-CmdLineArgs the same editor runs another project"), Targets({ Exe, TEXT("Other") }, FString(), Ours));
		TestTrue(TEXT("UE-CmdLineArgs with leading spaces and other switches"), Targets({ Exe, TEXT("-log") }, TEXT("   -NoSplash -project=") + Ours + TEXT(" -stdout"), Ours));
		TestFalse(TEXT("UE-CmdLineArgs naming a different project"), Targets({ Exe, TEXT("-log") }, TEXT("-project=") + OtherProject, Ours));
		TestTrue(TEXT("a quoted UE-CmdLineArgs path may hold spaces"), Targets({ Exe, TEXT("Other") }, TEXT("-project=\"") + OursSpaced + TEXT("\""), OursSpaced));
		TestTrue(TEXT("an argv -project= path may hold spaces"), Targets({ Exe, TEXT("-project=") + OursSpaced }, FString(), OursSpaced));

		// Only the project the engine opens counts: the first project= wins over the first token and over later project= values.
		TestFalse(TEXT("a positional project file overridden by -project= is not opened"), Targets({ Exe, Ours, TEXT("-project=") + OtherProject }, FString(), Ours));
		TestTrue(TEXT("-project= naming this project wins over another positional project file"), Targets({ Exe, OtherProject, TEXT("-project=") + Ours }, FString(), Ours));
		TestFalse(TEXT("a second -project= is not opened"), Targets({ Exe, TEXT("-project=") + OtherProject, TEXT("-project=") + Ours }, FString(), Ours));
		TestFalse(TEXT("a relative positional project file overridden by -project= is not opened"), Targets({ Exe, TEXT("Proj.uproject"), TEXT("-project=") + OtherProject }, FString(), Ours));
		TestFalse(TEXT("UE-CmdLineArgs -project= overrides a positional project file"), Targets({ Exe, Ours }, TEXT("-project=") + OtherProject, Ours));
		TestTrue(TEXT("an argv -project= wins over one in UE-CmdLineArgs"), Targets({ Exe, TEXT("-project=") + Ours }, TEXT("-project=") + OtherProject, Ours));
		TestFalse(TEXT("an argv -project= of another project wins over UE-CmdLineArgs naming this one"), Targets({ Exe, TEXT("-project=") + OtherProject }, TEXT("-project=") + Ours, Ours));
		TestTrue(TEXT("a positional project file without -project= is opened"), Targets({ Exe, Ours, TEXT("-game") }, FString(), Ours));

		const FString DottedGame = CanonicalProjectPath(Root / TEXT("My.Game/My.Game.uproject"));
		TestTrue(TEXT("game name with a dot"), Targets({ Exe, TEXT("My.Game") }, FString(), DottedGame));
		TestFalse(TEXT("another game name with a dot"), Targets({ Exe, TEXT("My.Other") }, FString(), DottedGame));

		TestTrue(TEXT("an unresolvable relative project file with this name counts"),
			DoesProcessCommandLineTargetProject({ Exe, TEXT("-project=Sub/Proj.uproject") }, FString(), Ours, CannotResolve));
		TestFalse(TEXT("an unresolvable relative project file with another name does not"),
			DoesProcessCommandLineTargetProject({ Exe, TEXT("-project=Sub/Other.uproject") }, FString(), Ours, CannotResolve));

		// An editor started without a project: whether it names none, and what its open files show.
		bool bNoProjectNamed = false;
		DoesProcessCommandLineTargetProject({ Exe, TEXT("-log") }, FString(), Ours, Resolve, &bNoProjectNamed);
		TestTrue(TEXT("no project named is reported"), bNoProjectNamed);
		DoesProcessCommandLineTargetProject({ Exe, TEXT("-project=") + OtherProject }, FString(), Ours, Resolve, &bNoProjectNamed);
		TestFalse(TEXT("a named project is not reported as none"), bNoProjectNamed);
		TestEqual(TEXT("the rebuilt command line quotes a spaced value and appends UE-CmdLineArgs"),
			BuildProcessCommandLine({ Exe, TEXT("-project=/a b/P.uproject"), TEXT("-log") }, TEXT("  -stdout")),
			FString(TEXT(" -project=\"/a b/P.uproject\" -log -EnvAfterHere -stdout")));

		const FString OtherDir = Root / TEXT("Other");
		auto IsOtherDir = [&OtherDir](const FString& Folder) { return Folder.Equals(OtherDir); };
		const FString OtherLog = OtherDir / TEXT("Saved/Logs/Other.log");
		const FString OursDir = FPaths::GetPath(Ours);
		TestTrue(TEXT("a log in another project's Saved/Logs shows another project"),
			DoOpenFilesShowAnotherProject({ TEXT("/dev/null"), TEXT("pipe:[12]"), OtherLog }, Ours, TEXT(" -log"), IsOtherDir));
		TestFalse(TEXT("a file open inside this project means it may be in use"),
			DoOpenFilesShowAnotherProject({ OtherLog, OursDir / TEXT("Content/Map.umap") }, Ours, TEXT(" -log"), IsOtherDir));
		TestFalse(TEXT("a log in this project's Saved/Logs means it is in use"),
			DoOpenFilesShowAnotherProject({ OursDir / TEXT("Saved/Logs/Proj.log") }, Ours, TEXT(" -log"), IsOtherDir));
		TestFalse(TEXT("no log of another project shows nothing"),
			DoOpenFilesShowAnotherProject({ TEXT("/opt/UE/Engine/Programs/UnrealEditor/Saved/Logs/UnrealEditor.log") }, Ours, TEXT(" -log"), IsOtherDir));
		TestFalse(TEXT("a Saved/Logs folder without a project file shows nothing"),
			DoOpenFilesShowAnotherProject({ Root / TEXT("Loose/Saved/Logs/X.log") }, Ours, TEXT(" -log"), IsOtherDir));
		TestFalse(TEXT("a moved log proves nothing"),
			DoOpenFilesShowAnotherProject({ OtherLog }, Ours, TEXT(" -ABSLOG=") + OtherLog, IsOtherDir));
		TestFalse(TEXT("a moved saved folder proves nothing"),
			DoOpenFilesShowAnotherProject({ OtherLog }, Ours, TEXT(" -log -EnvAfterHere -SavedDir=") + OtherDir / TEXT("Saved"), IsOtherDir));
		TestFalse(TEXT("a moved user folder proves nothing"),
			DoOpenFilesShowAnotherProject({ OtherLog }, Ours, TEXT(" -userdir=") + OtherDir, IsOtherDir));

#if PLATFORM_WINDOWS
		// Windows: another process's command line and UE-CmdLineArgs are read from the process itself.
		{
			const FString EnvName = TEXT("UE-CmdLineArgs");
			const FString SavedEnv = FPlatformMisc::GetEnvironmentVariable(*EnvName);
			ON_SCOPE_EXIT { FPlatformMisc::SetEnvironmentVar(*EnvName, *SavedEnv); };
			const FString ThisProject = CanonicalProjectPath(GetProjectFileFull());
			const FString OtherSpaced = TEXT("C:\\AM Test Dir\\Other.uproject");

			// This process: its executable, its arguments as the engine split them, and a variable set after it started.
			FPlatformMisc::SetEnvironmentVar(*EnvName, *(TEXT("-project=\"") + OtherSpaced + TEXT("\"")));
			FString ImagePath;
			TArray<FString> Args;
			FString Env;
			TestTrue(TEXT("reads this process"), ReadProcessLaunchInfo(FPlatformProcess::GetCurrentProcessId(), ImagePath, Args, Env));
			TestTrue(TEXT("the executable is an Unreal editor"), FPaths::GetCleanFilename(ImagePath).StartsWith(TEXT("UnrealEditor")));
			TestTrue(TEXT("argv[0] is the executable"), Args.Num() > 0 && FPaths::GetBaseFilename(Args[0]).StartsWith(TEXT("UnrealEditor")));
			const FString Rebuilt = BuildProcessCommandLine(Args, FString()).TrimStartAndEnd();
			TestTrue(FString::Printf(TEXT("the arguments rebuild the engine's command line (%s)"), *Rebuilt),
				FString(FCommandLine::GetOriginal()).TrimStartAndEnd().StartsWith(Rebuilt));
			TestEqual(TEXT("UE-CmdLineArgs is read"), Env, TEXT("-project=\"") + OtherSpaced + TEXT("\""));

			// Another process, which inherits UE-CmdLineArgs: its project is the one the variable names.
			auto CheckChild = [&](const FString& EnvValue, bool bExpectThisProject, const TCHAR* What)
			{
				FPlatformMisc::SetEnvironmentVar(*EnvName, *EnvValue);
				uint32 ChildId = 0;
				FProcHandle Child = FPlatformProcess::CreateProc(TEXT("C:\\Windows\\System32\\PING.EXE"), TEXT("-n 30 127.0.0.1"),
					false, true, true, &ChildId, 0, nullptr, nullptr);
				if (!TestTrue(FString::Printf(TEXT("%s: started a child process"), What), Child.IsValid() && ChildId != 0))
				{
					return;
				}
				ON_SCOPE_EXIT
				{
					FPlatformProcess::TerminateProc(Child);
					FPlatformProcess::CloseProc(Child);
				};
				FPlatformProcess::Sleep(0.5f);
				FString ChildImage;
				TArray<FString> ChildArgs;
				FString ChildEnv;
				TestTrue(FString::Printf(TEXT("%s: reads the child"), What), ReadProcessLaunchInfo(ChildId, ChildImage, ChildArgs, ChildEnv));
				TestEqual(FString::Printf(TEXT("%s: the child's executable"), What), FPaths::GetCleanFilename(ChildImage).ToUpper(), FString(TEXT("PING.EXE")));
				TestTrue(FString::Printf(TEXT("%s: the child's arguments"), What), ChildArgs.Num() == 4 && ChildArgs[1] == TEXT("-n") && ChildArgs[3] == TEXT("127.0.0.1"));
				TestEqual(FString::Printf(TEXT("%s: the child's UE-CmdLineArgs"), What), ChildEnv, EnvValue);
				TestEqual(FString::Printf(TEXT("%s: whether the child may run this project"), What), MayProcessTargetProject(ChildId, ThisProject), bExpectThisProject);
			};
			CheckChild(TEXT("-project=\"") + OtherSpaced + TEXT("\""), false, TEXT("another project"));
			CheckChild(TEXT("-project=\"") + ThisProject + TEXT("\""), true, TEXT("this project"));
			CheckChild(TEXT("-project=\"") + ThisProject.ToUpper() + TEXT("\""), true, TEXT("this project in other letter case"));
			CheckChild(TEXT("-log"), true, TEXT("no project named"));
			TestTrue(TEXT("a process that cannot be read may run this project"), MayProcessTargetProject(4, ThisProject));
		}
#endif
	}

	// Rollback ordering goes by when a job last changed content, not when it started.
	{
		const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();
		const FString Base = TEXT("/Game/_AMR15C_") + Tag;
		const FString ThisId = MakeJobId();
		const FString OtherId = MakeJobId();
		ON_SCOPE_EXIT
		{
			Files.DeleteDirectory(*GetJobDirectory(ThisId), false, true);
			Files.DeleteDirectory(*GetJobDirectory(OtherId), false, true);
		};

		// B ran from 09:00 and moved at 10:00.
		const FAssetMoverReport ThisSaved = SafetyMakeReport(ThisId, Base / TEXT("PackB"), Base / TEXT("Moved/PackB"),
			TEXT("2026-01-01T09:00:00.000Z"), TEXT("done"), TEXT("2026-01-01T10:00:00.000Z"));
		TestTrue(TEXT("wrote this job's report"), SaveJson(ThisSaved, GetJobDirectory(ThisId) / TEXT("report.json")));
		FAssetMoverReport ThisReport;
		TestTrue(TEXT("read this job's report"), LoadJson(ThisReport, GetJobDirectory(ThisId) / TEXT("report.json")));
		TestEqual(TEXT("content time is the Move finish"), GetContentChangedUtc(GetJobDirectory(ThisId), ThisReport), FString(TEXT("2026-01-01T10:00:00.000Z")));

		// A started at 08:00 (before B), was stopped before Backup, and was resumed to move into B's pack at 11:00.
		FAssetMoverReport OtherSaved = SafetyMakeReport(OtherId, Base / TEXT("PackA"), Base / TEXT("Moved/PackB/Sub"),
			TEXT("2026-01-01T08:00:00.000Z"), TEXT("done"), TEXT("2026-01-01T11:00:00.000Z"));
		TestTrue(TEXT("wrote the other job's report"), SaveJson(OtherSaved, GetJobDirectory(OtherId) / TEXT("report.json")));
		FAssetMoverReport OtherReport;
		TestTrue(TEXT("read the other job's report"), LoadJson(OtherReport, GetJobDirectory(OtherId) / TEXT("report.json")));
		TestTrue(TEXT("a job that started first but moved later blocks rolling back B"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, OtherReport));
		TestFalse(TEXT("B does not block rolling back the job that moved after it"), IsLaterOverlappingJob(OtherReport.Job, OtherReport, ThisId, ThisReport));
		TestFalse(TEXT("a job never blocks itself"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, ThisId, ThisReport));

		FAssetMoverReport Earlier = OtherReport;
		SafetyFindStage(Earlier, TEXT("Move"))->StartedUtc = TEXT("2026-01-01T09:30:00.000Z");
		SafetyFindStage(Earlier, TEXT("Move"))->FinishedUtc = TEXT("2026-01-01T09:30:00.000Z");
		TestFalse(TEXT("a job that moved before B does not block it"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, Earlier));

		FAssetMoverReport Stopped = OtherReport;
		SafetyFindStage(Stopped, TEXT("Move"))->Status = TEXT("stopped");
		SafetyFindStage(Stopped, TEXT("Move"))->Detail = StoppedBeforeStartDetail;
		TestFalse(TEXT("a Move stopped before it began changed nothing"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, Stopped));
		FAssetMoverReport LegacyStopped = OtherReport;
		SafetyFindStage(LegacyStopped, TEXT("Move"))->Status = TEXT("stopped");
		SafetyFindStage(LegacyStopped, TEXT("Move"))->Detail = TEXT("Stopped by request.");
		TestTrue(TEXT("a v0.1.0 stopped Move may have run, so it blocks"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, LegacyStopped));

		FAssetMoverReport RolledBack = OtherReport;
		RolledBack.Status = TEXT("rolled_back");
		TestFalse(TEXT("a rolled back job does not block"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, RolledBack));

		// A v0.1.0 report has no stage times: an unfinished Move of another job counts up to that job's last save.
		FAssetMoverReport Running = OtherReport;
		SafetyFindStage(Running, TEXT("Move"))->Status = TEXT("running");
		SafetyFindStage(Running, TEXT("Move"))->FinishedUtc.Reset();
		SafetyFindStage(Running, TEXT("Move"))->StartedUtc.Reset();
		Running.UpdatedUtc = TEXT("2026-01-01T10:30:00.000Z");
		TestTrue(TEXT("a v0.1.0 Move that never finished counts up to the other job's last save"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, Running));

		// This job's own unfinished v0.1.0 Move counts from its start, since the run asking refreshes its UpdatedUtc.
		FAssetMoverReport ThisUnfinished = ThisReport;
		SafetyFindStage(ThisUnfinished, TEXT("Move"))->Status = TEXT("running");
		SafetyFindStage(ThisUnfinished, TEXT("Move"))->FinishedUtc.Reset();
		SafetyFindStage(ThisUnfinished, TEXT("Move"))->StartedUtc.Reset();
		ThisUnfinished.UpdatedUtc = TEXT("2026-01-01T23:00:00.000Z");
		TestEqual(TEXT("an unfinished Move of this job counts from its start"), GetContentChangedUtc(GetJobDirectory(ThisId), ThisUnfinished, false), FString(TEXT("2026-01-01T09:00:00.000Z")));
		TestTrue(TEXT("so a job that moved after this one started still blocks"), IsLaterOverlappingJob(ThisUnfinished.Job, ThisUnfinished, OtherId, Earlier));

		// A ClearDestination that refused before deleting changed nothing; one that started deleting did.
		FAssetMoverReport ClearOnly = OtherReport;
		SafetyFindStage(ClearOnly, TEXT("Move"))->Status = TEXT("pending");
		SafetyFindStage(ClearOnly, TEXT("Move"))->FinishedUtc.Reset();
		SafetyFindStage(ClearOnly, TEXT("ClearDestination"))->Status = TEXT("failed");
		SafetyFindStage(ClearOnly, TEXT("ClearDestination"))->FinishedUtc = TEXT("2026-01-01T12:00:00.000Z");
		TestFalse(TEXT("a ClearDestination that refused does not block"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, ClearOnly));
		TestTrue(TEXT("wrote clear-started marker"), FFileHelper::SaveStringToFile(OtherId, *(GetJobDirectory(OtherId) / TEXT("clear-started.txt"))));
		TestTrue(TEXT("a ClearDestination that started deleting blocks"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, ClearOnly));
		TestTrue(TEXT("removed clear-started marker"), Files.Delete(*(GetJobDirectory(OtherId) / TEXT("clear-started.txt")), false, true, true));
		FAssetMoverReport ClearNothing = ClearOnly;
		SafetyFindStage(ClearNothing, TEXT("ClearDestination"))->Status = TEXT("done");
		ClearNothing.Warnings.Add(TEXT("The destination was empty, so nothing will be replaced."));
		TestFalse(TEXT("a ClearDestination with nothing to replace does not block"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, ClearNothing));
		FAssetMoverReport ClearDone = ClearOnly;
		SafetyFindStage(ClearDone, TEXT("ClearDestination"))->Status = TEXT("done");
		TestTrue(TEXT("a finished ClearDestination blocks"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, ClearDone));

		// A later job on a mount that is neither loaded nor a known plugin cannot share a folder with this one; a later unrelated job
		// does not block either.
		FAssetMoverReport Unmounted = OtherReport;
		Unmounted.Job.Source = TEXT("/AMR15NoMount") + Tag + TEXT("/Pack");
		Unmounted.Job.Destination = TEXT("/AMR15NoMount") + Tag + TEXT("/Moved/Pack");
		TestFalse(TEXT("a later job on a mount that no longer exists does not block"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, Unmounted));
		FAssetMoverReport Unrelated = OtherReport;
		Unrelated.Job.Source = TEXT("/Game/_AMR15U_") + Tag + TEXT("/Pack");
		Unrelated.Job.Destination = TEXT("/Game/_AMR15U_") + Tag + TEXT("/Moved");
		TestFalse(TEXT("a later job in unrelated folders does not block"), IsLaterOverlappingJob(ThisReport.Job, ThisReport, OtherId, Unrelated));
	}

	return true;
}

namespace
{
	/** A job report with one Move stage, for content-time ordering checks. Stage times may be empty (a v0.1.0 report). */
	FAssetMoverReport SafetyMakeMoveReport(const FString& JobId, const FString& Source, const FString& Destination, const TCHAR* ReportStartedUtc,
		const TCHAR* ReportUpdatedUtc, const TCHAR* MoveStatus, const TCHAR* MoveStartedUtc, const TCHAR* MoveFinishedUtc)
	{
		FAssetMoverReport Report;
		Report.Job.JobId = JobId;
		Report.Job.Source = Source;
		Report.Job.Destination = Destination;
		Report.Status = TEXT("failed");
		Report.StartedUtc = ReportStartedUtc;
		Report.UpdatedUtc = ReportUpdatedUtc;
		FAssetMoverStage Clear;
		Clear.Name = TEXT("ClearDestination");
		Clear.Status = TEXT("skipped");
		Report.Stages.Add(Clear);
		FAssetMoverStage Move;
		Move.Name = TEXT("Move");
		Move.Status = MoveStatus;
		Move.StartedUtc = MoveStartedUtc;
		Move.FinishedUtc = MoveFinishedUtc;
		Report.Stages.Add(Move);
		return Report;
	}

	/** A report whose only stage that may have changed content is ClearDestination. */
	FAssetMoverReport SafetyMakeClearReport(const TCHAR* ClearStatus, const TCHAR* ClearStartedUtc)
	{
		FAssetMoverReport Report;
		Report.Job.JobId = TEXT("R16Clear");
		Report.Job.Source = TEXT("/Game/_AMR16Clear/Pack");
		Report.Job.Destination = TEXT("/Game/_AMR16Clear/Moved");
		Report.StartedUtc = TEXT("2026-01-01T08:00:00.000Z");
		Report.UpdatedUtc = Report.StartedUtc;
		FAssetMoverStage Clear;
		Clear.Name = TEXT("ClearDestination");
		Clear.Status = ClearStatus;
		Clear.StartedUtc = ClearStartedUtc;
		Report.Stages.Add(Clear);
		FAssetMoverStage Move;
		Move.Name = TEXT("Move");
		Move.Status = TEXT("pending");
		Report.Stages.Add(Move);
		return Report;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverConfigOverridesAndLegacyJobsTest,
	"AssetMover.Safety.ConfigOverridesAndLegacyJobs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverConfigOverridesAndLegacyJobsTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8).ToLower();

	// Content-time ordering uses each stage's own StartedUtc/FinishedUtc, never the report's UpdatedUtc when a stage has a time.
	{
		const FString Base = TEXT("/Game/_AMR16O_") + Tag;
		const FString AId = TEXT("R16A-") + Tag;
		const FString BId = TEXT("R16B-") + Tag;
		const TCHAR* T0 = TEXT("2026-01-01T09:00:00.000Z");
		const TCHAR* T1 = TEXT("2026-01-01T11:00:00.000Z");
		const TCHAR* T2 = TEXT("2026-01-01T12:00:00.000Z");
		const TCHAR* T3 = TEXT("2026-01-01T13:00:00.000Z");
		const TCHAR* T9 = TEXT("2026-01-01T23:00:00.000Z");

		// A moved its pack at T2. B (started at T0) moved into A's destination: its Move ran again from T3 and is still marked
		// running, with the FinishedUtc T1 of an earlier attempt left over.
		const FAssetMoverReport A = SafetyMakeMoveReport(AId, Base / TEXT("PackA"), Base / TEXT("Moved/PackA"), T2, T2, TEXT("done"), T2, T2);
		const FAssetMoverReport B = SafetyMakeMoveReport(BId, Base / TEXT("PackB"), Base / TEXT("Moved/PackA/Sub"), T0, T9, TEXT("running"), T3, T1);
		TestEqual(TEXT("a re-run Move counts from its newer start, not the stale finish"), GetContentChangedUtc(GetJobDirectory(BId), B, true), FString(T3));
		TestEqual(TEXT("the same time when it is this job asking"), GetContentChangedUtc(GetJobDirectory(BId), B, false), FString(T3));
		TestTrue(TEXT("B re-ran after A moved, so B blocks rolling back A"), IsLaterOverlappingJob(A.Job, A, BId, B));
		TestFalse(TEXT("A does not block rolling back B"), IsLaterOverlappingJob(B.Job, B, AId, A));

		// B moved before A (Move started at T1) and a later resume of B failed, refreshing B's UpdatedUtc to T9. Exactly one job
		// may block the other, in both orders.
		const FAssetMoverReport BEarly = SafetyMakeMoveReport(BId, Base / TEXT("PackB"), Base / TEXT("Moved/PackA/Sub"), T0, T9, TEXT("failed"), T1, TEXT(""));
		TestFalse(TEXT("B's refreshed UpdatedUtc does not make it look later than A"), IsLaterOverlappingJob(A.Job, A, BId, BEarly));
		TestTrue(TEXT("A moved after B, so A blocks rolling back B"), IsLaterOverlappingJob(BEarly.Job, BEarly, AId, A));

		const FAssetMoverReport BLate = SafetyMakeMoveReport(BId, Base / TEXT("PackB"), Base / TEXT("Moved/PackA/Sub"), T0, T9, TEXT("failed"), T3, TEXT(""));
		TestTrue(TEXT("B moved after A, so B blocks rolling back A"), IsLaterOverlappingJob(A.Job, A, BId, BLate));
		TestFalse(TEXT("B's early report start does not make A look later than B"), IsLaterOverlappingJob(BLate.Job, BLate, AId, A));

		// A finished stage of the current code: the latest of its two times.
		const FAssetMoverReport BDone = SafetyMakeMoveReport(BId, Base / TEXT("PackB"), Base / TEXT("Moved/PackA/Sub"), T0, T9, TEXT("done"), T1, T3);
		TestEqual(TEXT("a finished Move counts at its finish"), GetContentChangedUtc(GetJobDirectory(BId), BDone, true), FString(T3));
		// A v0.1.0 report with no stage times keeps the conservative ends.
		const FAssetMoverReport BLegacy = SafetyMakeMoveReport(BId, Base / TEXT("PackB"), Base / TEXT("Moved/PackA/Sub"), T0, T9, TEXT("running"), TEXT(""), TEXT(""));
		TestEqual(TEXT("another job's v0.1.0 Move counts up to its last save"), GetContentChangedUtc(GetJobDirectory(BId), BLegacy, true), FString(T9));
		TestEqual(TEXT("this job's v0.1.0 Move counts from its start"), GetContentChangedUtc(GetJobDirectory(BId), BLegacy, false), FString(T0));
		// A Move that never ran falls back to the report's start.
		const FAssetMoverReport BPending = SafetyMakeMoveReport(BId, Base / TEXT("PackB"), Base / TEXT("Moved/PackA/Sub"), T0, T9, TEXT("pending"), TEXT(""), TEXT(""));
		TestEqual(TEXT("a job whose Move never ran uses its start"), GetContentChangedUtc(GetJobDirectory(BId), BPending, true), FString(T0));
		TestFalse(TEXT("and does not block"), IsLaterOverlappingJob(A.Job, A, BId, BPending));
	}

	// ClearDestination without clear-started.txt: only a report without stage times (v0.1.0) counts a running or failed clear.
	{
		const FString NoMarkerDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / (TEXT("R16NoMarker-") + Tag));
		const TCHAR* Started = TEXT("2026-01-01T08:00:01.000Z");
		TestTrue(TEXT("v0.1.0 clear left running may have deleted files"), HasClearedDestination(NoMarkerDir, SafetyMakeClearReport(TEXT("running"), TEXT(""))));
		TestTrue(TEXT("v0.1.0 clear that failed part way may have deleted files"), HasClearedDestination(NoMarkerDir, SafetyMakeClearReport(TEXT("failed"), TEXT(""))));
		TestFalse(TEXT("a running clear with StartedUtc and no marker had not started deleting"), HasClearedDestination(NoMarkerDir, SafetyMakeClearReport(TEXT("running"), Started)));
		TestFalse(TEXT("a clear with StartedUtc that failed without a marker refused before deleting"), HasClearedDestination(NoMarkerDir, SafetyMakeClearReport(TEXT("failed"), Started)));
		TestTrue(TEXT("a v0.1.0 clear that was stopped after it began may have deleted files"), HasClearedDestination(NoMarkerDir, SafetyMakeClearReport(TEXT("stopped"), TEXT(""))));
		FAssetMoverReport StoppedBefore = SafetyMakeClearReport(TEXT("stopped"), TEXT(""));
		StoppedBefore.Stages[0].Detail = StoppedBeforeStartDetail;
		TestFalse(TEXT("a clear stopped before it began deleted nothing"), HasClearedDestination(NoMarkerDir, StoppedBefore));
		TestFalse(TEXT("a pending clear deleted nothing"), HasClearedDestination(NoMarkerDir, SafetyMakeClearReport(TEXT("pending"), TEXT(""))));
		TestTrue(TEXT("a finished clear counts with or without StartedUtc"), HasClearedDestination(NoMarkerDir, SafetyMakeClearReport(TEXT("done"), Started)));
		FAssetMoverReport EmptyLegacy = SafetyMakeClearReport(TEXT("failed"), TEXT(""));
		EmptyLegacy.Warnings.Add(TEXT("The destination was empty, so nothing will be replaced."));
		TestFalse(TEXT("a v0.1.0 clear with nothing to replace deleted nothing"), HasClearedDestination(NoMarkerDir, EmptyLegacy));
	}

	// Cleanup trusts the backup folder's owner marker over the report.
	{
		const FString JobId = TEXT("R16Own-") + Tag;
		const FString BackupDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups") / JobId);
		ON_SCOPE_EXIT { Files.DeleteDirectory(*BackupDir, false, true); };
		TestTrue(TEXT("made backup folder"), Files.MakeDirectory(*(BackupDir / TEXT("Source")), true));
		TestTrue(TEXT("wrote backup file"), FFileHelper::SaveStringToFile(TEXT("copy"), *(BackupDir / TEXT("Source/A.uasset"))));
		FAssetMoverReport Report;
		Report.Job.JobId = JobId;
		Report.ProjectFile = GetProjectFileFull();
		Report.BackupDir = BackupDir;
		const FString ThisProject = CanonicalProjectPath(GetProjectFileFull());
		const FString Marker = BackupDir / TEXT("asset-mover-backup.txt");
		FString Reason;
		TestTrue(TEXT("a backup without a marker keeps the location check"), IsBackupOwnedByCurrentProject(Report, Reason));

		TestTrue(TEXT("wrote own marker"), FFileHelper::SaveStringToFile(JobId + TEXT("\n") + ThisProject + TEXT("\n"), *Marker));
		TestTrue(TEXT("a backup claimed by this job and project is owned"), IsBackupOwnedByCurrentProject(Report, Reason));

		const FString OtherProject = CanonicalProjectPath(FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("../R16Other/R16Other.uproject")));
		TestTrue(TEXT("wrote another project's marker"), FFileHelper::SaveStringToFile(JobId + TEXT("\n") + OtherProject + TEXT("\n"), *Marker));
		TestFalse(TEXT("a backup another project claimed with the same job id is not owned"), IsBackupOwnedByCurrentProject(Report, Reason));
		TestTrue(TEXT("the reason says it belongs to another job or project"), Reason.Contains(TEXT("another job or project")));

		TestTrue(TEXT("wrote another job's marker"), FFileHelper::SaveStringToFile(TEXT("R16Someone-") + Tag + TEXT("\n") + ThisProject + TEXT("\n"), *Marker));
		TestFalse(TEXT("a backup another job claimed is not owned"), IsBackupOwnedByCurrentProject(Report, Reason));

		TestTrue(TEXT("wrote damaged marker"), FFileHelper::SaveStringToFile(JobId, *Marker));
		TestFalse(TEXT("a backup whose marker is damaged is not owned"), IsBackupOwnedByCurrentProject(Report, Reason));
		TestFalse(TEXT("and the refusal explains why"), Reason.IsEmpty());
	}

	// Redirect lines the engine drops or reads as another redirect are not counted as working.
	{
		auto AddPack = [](const FString& RedirectLine)
		{
			FString Out;
			FString Error;
			return AddRedirectToIniText(TEXT("[CoreRedirects]\n") + RedirectLine + TEXT("\n"), TEXT("/Game/Pack"), TEXT("/Game/Moved"), Out, Error);
		};
		TestTrue(TEXT("the exact line is still a working redirect"),
			AddPack(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true)")) == ERedirectEdit::AlreadyPresent);
		TestTrue(TEXT("names differing only in case are a working redirect"),
			AddPack(TEXT("+PackageRedirects=(OldName=\"/game/pack/...\",NewName=\"/game/moved/\",MatchWildcard=true)")) == ERedirectEdit::AlreadyPresent);
		TestTrue(TEXT("a line with ValueChanges the engine cannot parse is dropped, so it is not counted"),
			AddPack(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true,ValueChanges=(Broken))")) == ERedirectEdit::Added);
		TestTrue(TEXT("ValueChanges is found in any case"),
			AddPack(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true,valuechanges=((\"A\",\"B\")))")) == ERedirectEdit::Added);
		TestTrue(TEXT("ValueChanges is found even after other letters, as the engine searches plain text"),
			AddPack(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true,XValueChanges=1)")) == ERedirectEdit::Added);
		TestTrue(TEXT("a NewName without the trailing slash redirects into other names, so it is not counted"),
			AddPack(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved\",MatchWildcard=true)")) == ERedirectEdit::Added);
		TestTrue(TEXT("an OldName without the leading slash matches nothing, so it is not counted"),
			AddPack(TEXT("+PackageRedirects=(OldName=\"Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true)")) == ERedirectEdit::Added);
		TestTrue(TEXT("an OldName with a doubled slash matches nothing, so it is not counted"),
			AddPack(TEXT("+PackageRedirects=(OldName=\"/Game/Pack//...\",NewName=\"/Game/Moved/\",MatchWildcard=true)")) == ERedirectEdit::Added);
		TestTrue(TEXT("a line with ValueChanges to another target still conflicts"),
			AddPack(TEXT("+PackageRedirects=(OldName=\"/Game/Pack/...\",NewName=\"/Game/Other/\",MatchWildcard=true,ValueChanges=(Broken))")) == ERedirectEdit::Conflict);
	}

	// -DefEngineIni= replaces DefaultEngine.ini, from the command line or UE-CmdLineArgs; other config switches do not.
	{
		const FString DefaultIni = GetDefaultEngineIniPath();
		FString Switch;
		TestFalse(TEXT("no switches"), FindDefaultEngineIniOverride(FString(), FString(), DefaultIni, Switch));
		TestTrue(TEXT("-DefEngineIni on the command line"), FindDefaultEngineIniOverride(TEXT("-log -DefEngineIni=/elsewhere/Engine.ini -stdout"), FString(), DefaultIni, Switch));
		TestTrue(TEXT("the switch is named"), Switch.Contains(TEXT("-DefEngineIni=/elsewhere/Engine.ini")));
		TestTrue(TEXT("and where it came from"), Switch.Contains(TEXT("command line")));
		TestTrue(TEXT("-DefEngineIni in UE-CmdLineArgs, any case"), FindDefaultEngineIniOverride(TEXT("-log"), TEXT("-defengineini=Other.ini"), DefaultIni, Switch));
		TestTrue(TEXT("names UE-CmdLineArgs"), Switch.Contains(TEXT("UE-CmdLineArgs")));
		TestTrue(TEXT("a quoted value with spaces"), FindDefaultEngineIniOverride(TEXT("-DefEngineIni=\"/a b/Engine.ini\""), FString(), DefaultIni, Switch));
		TestTrue(TEXT("the quoted value is read whole"), Switch.Contains(TEXT("/a b/Engine.ini")));
		TestTrue(TEXT("an empty value drops DefaultEngine.ini"), FindDefaultEngineIniOverride(TEXT("-log -DefEngineIni="), FString(), DefaultIni, Switch));
		// FParse::Value skips spaces after '=', so the engine reads the next switch as the file name: still an override.
		TestTrue(TEXT("a value the engine reads from the next token"), FindDefaultEngineIniOverride(TEXT("-DefEngineIni= -log"), FString(), DefaultIni, Switch));
		TestFalse(TEXT("a value naming DefaultEngine.ini itself changes nothing"),
			FindDefaultEngineIniOverride(TEXT("-DefEngineIni=\"") + FPaths::ConvertRelativePathToFull(DefaultIni) + TEXT("\""), FString(), DefaultIni, Switch));
		TestFalse(TEXT("other config switches are not overrides of DefaultEngine.ini"),
			FindDefaultEngineIniOverride(TEXT("-EngineIni=/x/Engine.ini -ini:Engine:[Core.Log]:LogTemp=Verbose -CustomConfig=Steam"), TEXT("-GameIni=/x/Game.ini"), DefaultIni, Switch));
		TestFalse(TEXT("a switch that only ends in DefEngineIni is not read by the engine"), FindDefaultEngineIniOverride(TEXT("-XDefEngineIni=/x/Engine.ini"), FString(), DefaultIni, Switch));
		TestFalse(TEXT("a switch for another config file"), FindDefaultEngineIniOverride(TEXT("-DefGameIni=/x/Game.ini"), FString(), DefaultIni, Switch));
	}

	// Mounts that are not loaded resolve through their plugin; a mount with no plugin cannot share a folder.
	{
		const FString Gone = TEXT("/AMR16Gone") + Tag;
		TestFalse(TEXT("a path on a mount with no plugin does not overlap a project folder"), ContentPathsOverlap(Gone / TEXT("Pack"), TEXT("/Game/_AMR16/Pack"), true));
		TestTrue(TEXT("names nested under that mount still overlap"), ContentPathsOverlap(Gone / TEXT("Pack"), Gone / TEXT("Pack/Sub"), true));
		TestFalse(TEXT("sibling names under that mount do not"), ContentPathsOverlap(Gone / TEXT("Pack"), Gone / TEXT("Other"), true));

		for (const TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetDiscoveredPlugins())
		{
			FString MountedDir;
			const FString PluginPath = TEXT("/") + Plugin->GetName() + TEXT("/_AMR16Pack");
			if (Plugin->IsEnabled() || !Plugin->CanContainContent() || ContentPathToDirectory(PluginPath, MountedDir))
			{
				continue;
			}
			TestFalse(*FString::Printf(TEXT("disabled plugin %s is compared on disk and does not overlap the project"), *Plugin->GetName()),
				ContentPathsOverlap(PluginPath, TEXT("/Game/_AMR16/Pack"), true));
			TestTrue(*FString::Printf(TEXT("disabled plugin %s folders nest by name"), *Plugin->GetName()),
				ContentPathsOverlap(PluginPath, PluginPath / TEXT("Sub"), true));
			break;
		}
	}

	// A job that started deleting a destination but whose report cannot be read blocks, and the message names its folder.
	{
		const FString JobId = TEXT("R16Bad-") + Tag;
		const FString JobDir = GetJobDirectory(JobId);
		ON_SCOPE_EXIT { Files.DeleteDirectory(*JobDir, false, true); };
		TestTrue(TEXT("wrote damaged report"), FFileHelper::SaveStringToFile(TEXT("{ not json"), *(JobDir / TEXT("report.json"))));
		FAssetMoverReport Loaded;
		TestFalse(TEXT("the damaged report does not load"), LoadJson(Loaded, JobDir / TEXT("report.json")));

		FAssetMoverJob ThisJob;
		ThisJob.JobId = TEXT("R16This-") + Tag;
		ThisJob.Source = TEXT("/Game/_AMR16Bad/Pack");
		ThisJob.Destination = TEXT("/Game/_AMR16Bad/Moved");
		FAssetMoverReport ThisReport;
		ThisReport.Job = ThisJob;
		ThisReport.StartedUtc = TEXT("2026-01-01T09:00:00.000Z");
		TestFalse(TEXT("an unreadable job that never cleared anything does not block"), IsLaterOverlappingJob(ThisJob, ThisReport, JobId, Loaded));
		TestTrue(TEXT("wrote clear-started marker"), FFileHelper::SaveStringToFile(JobId, *(JobDir / TEXT("clear-started.txt"))));
		TestTrue(TEXT("an unreadable job that started deleting blocks"), IsLaterOverlappingJob(ThisJob, ThisReport, JobId, Loaded));
		const FString Message = DescribeUnreadableJobReport(JobId);
		TestTrue(TEXT("the message says the report cannot be read"), Message.Contains(TEXT("cannot be read")));
		TestTrue(TEXT("the message names the job folder"), Message.Contains(JobDir));

		FAssetMoverReport Readable;
		Readable.Job.JobId = JobId;
		Readable.Job.Source = TEXT("/Game/_AMR16Bad/Elsewhere");
		Readable.Job.Destination = TEXT("/Game/_AMR16Bad/Elsewhere2");
		TestTrue(TEXT("repaired the report"), SaveJson(Readable, JobDir / TEXT("report.json")));
		TestTrue(TEXT("a readable report has no unreadable message"), DescribeUnreadableJobReport(JobId).IsEmpty());
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAssetMoverBackupsPathsAndLegacyReportsTest,
	"AssetMover.Safety.BackupsPathsAndLegacyReports",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FAssetMoverBackupsPathsAndLegacyReportsTest::RunTest(const FString& Parameters)
{
	using namespace AssetMover;
	IFileManager& Files = IFileManager::Get();
	const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Right(12).ToLower();
	const FString TestRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Tests") / (TEXT("R17-") + Tag));
	// The directory links can be dangling by teardown. Remove the links themselves even then.
	ON_SCOPE_EXIT
	{
		FString CleanupError;
		TestTrue(TEXT("removed the scratch folder and its links"), DeleteDirectoryNoFollow(TestRoot, CleanupError));
	};

	// A backup folder's owner marker: none (v0.1.0) is accepted, this job and project is accepted, anything else is refused.
	{
		const FString BackupDir = TestRoot / TEXT("Backup");
		const FString JobId = TEXT("R17Job-") + Tag;
		const FString Marker = BackupDir / TEXT("asset-mover-backup.txt");
		const FString ThisProject = CanonicalProjectPath(GetProjectFileFull());
		FString Reason;
		TestTrue(TEXT("made the backup folder"), Files.MakeDirectory(*BackupDir, true));
		TestTrue(TEXT("a folder without a marker is accepted"), CheckBackupOwnerMarker(BackupDir, JobId, Reason));
		TestTrue(TEXT("wrote own marker"), FFileHelper::SaveStringToFile(JobId + TEXT("\n") + ThisProject + TEXT("\n"), *Marker));
		TestTrue(TEXT("this job's marker is accepted"), CheckBackupOwnerMarker(BackupDir, JobId, Reason));
		TestTrue(TEXT("wrote another project's marker"), FFileHelper::SaveStringToFile(JobId + TEXT("\n") + ThisProject + TEXT("-other\n"), *Marker));
		TestFalse(TEXT("another project's marker is refused"), CheckBackupOwnerMarker(BackupDir, JobId, Reason));
		TestTrue(TEXT("the reason says it belongs to another job or project"), Reason.Contains(TEXT("another job or project")));
		TestTrue(TEXT("wrote another job's marker"), FFileHelper::SaveStringToFile(TEXT("OtherJob\n") + ThisProject + TEXT("\n"), *Marker));
		TestFalse(TEXT("another job's marker is refused"), CheckBackupOwnerMarker(BackupDir, JobId, Reason));
		TestTrue(TEXT("wrote an unreadable marker"), FFileHelper::SaveStringToFile(TEXT("\n"), *Marker));
		TestFalse(TEXT("an unreadable marker is refused"), CheckBackupOwnerMarker(BackupDir, JobId, Reason));
	}

#if PLATFORM_UNIX || PLATFORM_MAC
	// A linked DefaultEngine.ini: a -DefEngineIni= naming the link's target is an override, because writing the redirects replaces
	// the link with a plain file and the engine would then load the target without them.
	{
		const FString Target = TestRoot / TEXT("Shared/SharedEngine.ini");
		const FString Link = TestRoot / TEXT("Config/DefaultEngine.ini");
		TestTrue(TEXT("wrote the shared ini"), FFileHelper::SaveStringToFile(TEXT("[Core.Log]\n"), *Target));
		TestTrue(TEXT("made the config folder"), Files.MakeDirectory(*FPaths::GetPath(Link), true));
		if (TestEqual(TEXT("linked DefaultEngine.ini"), symlink(TCHAR_TO_UTF8(*Target), TCHAR_TO_UTF8(*Link)), 0))
		{
			FString Switch;
			TestTrue(TEXT("a value naming the link target is an override"),
				FindDefaultEngineIniOverride(TEXT("-DefEngineIni=\"") + Target + TEXT("\""), FString(), Link, Switch));
			TestFalse(TEXT("a value naming the link itself is not"),
				FindDefaultEngineIniOverride(TEXT("-DefEngineIni=\"") + Link + TEXT("\""), FString(), Link, Switch));
		}
		// The same plain file reached through a linked parent folder is the file the redirects are written to.
		const FString RealConfig = TestRoot / TEXT("RealConfig");
		const FString LinkedConfig = TestRoot / TEXT("LinkedConfig");
		TestTrue(TEXT("wrote the real ini"), FFileHelper::SaveStringToFile(TEXT("[Core.Log]\n"), *(RealConfig / TEXT("DefaultEngine.ini"))));
		if (TestEqual(TEXT("linked the config folder"), symlink(TCHAR_TO_UTF8(*RealConfig), TCHAR_TO_UTF8(*LinkedConfig)), 0))
		{
			FString Switch;
			TestFalse(TEXT("a value naming the same file through the folder link is not an override"),
				FindDefaultEngineIniOverride(TEXT("-DefEngineIni=\"") + RealConfig / TEXT("DefaultEngine.ini") + TEXT("\""), FString(), LinkedConfig / TEXT("DefaultEngine.ini"), Switch));
		}
	}
#endif

	// Rollback ordering for a job whose mount and plugin are both gone now: its folders are compared through the folders on disk its
	// report recorded when it ran.
	{
		FString GameDir;
		if (TestTrue(TEXT("mapped a /Game folder"), ContentPathToDirectory(TEXT("/Game/_AMR17Moved_") + Tag, GameDir)))
		{
			FAssetMoverJob ThisJob;
			ThisJob.JobId = TEXT("R17This-") + Tag;
			ThisJob.Source = TEXT("/Game/_AMR17Old_") + Tag;
			ThisJob.Destination = TEXT("/Game/_AMR17Moved_") + Tag;
			FAssetMoverReport ThisReport = SafetyMakeReport(ThisJob.JobId, ThisJob.Source, ThisJob.Destination, TEXT("2026-01-01T09:00:00.000Z"),
				TEXT("done"), TEXT("2026-01-01T09:30:00.000Z"));
			ThisReport.Job = ThisJob;

			const FString OtherId = TEXT("R17Other-") + Tag;
			FAssetMoverReport Other = SafetyMakeReport(OtherId, TEXT("/R17Gone") + Tag + TEXT("/Pack"), TEXT("/R17Gone") + Tag + TEXT("/Moved/Addon"),
				TEXT("2026-01-01T10:00:00.000Z"), TEXT("done"), TEXT("2026-01-01T10:30:00.000Z"));
			TestFalse(TEXT("without recorded folders a job on a vanished mount does not overlap"), IsLaterOverlappingJob(ThisJob, ThisReport, OtherId, Other));
			Other.DestinationDiskDir = GameDir / TEXT("Addon");
			TestTrue(TEXT("its recorded destination inside this job's destination overlaps"), IsLaterOverlappingJob(ThisJob, ThisReport, OtherId, Other));
			Other.DestinationDiskDir = TestRoot / TEXT("Elsewhere");
			TestFalse(TEXT("a recorded folder elsewhere does not overlap"), IsLaterOverlappingJob(ThisJob, ThisReport, OtherId, Other));

			// A plugin pointed at another folder since: its paths still resolve, but elsewhere; the recorded folder still counts.
			FAssetMoverReport Remounted = SafetyMakeReport(OtherId, TEXT("/Game/_AMR17ElseSrc_") + Tag, TEXT("/Game/_AMR17ElseDst_") + Tag,
				TEXT("2026-01-01T10:00:00.000Z"), TEXT("done"), TEXT("2026-01-01T10:30:00.000Z"));
			TestFalse(TEXT("unrelated resolved folders do not overlap"), IsLaterOverlappingJob(ThisJob, ThisReport, OtherId, Remounted));
			Remounted.DestinationDiskDir = GameDir / TEXT("Addon");
			TestTrue(TEXT("a recorded folder inside this job's destination overlaps although the path now resolves elsewhere"),
				IsLaterOverlappingJob(ThisJob, ThisReport, OtherId, Remounted));

			// An interrupted rollback whose job's mount is gone is still found through its recorded folder.
			const FString RollbackJobId = TEXT("R17Rollback-") + Tag;
			const FString RollbackJobDir = GetJobDirectory(RollbackJobId);
			ON_SCOPE_EXIT { Files.DeleteDirectory(*RollbackJobDir, false, true); };
			FAssetMoverReport Interrupted = Other;
			Interrupted.Job.JobId = RollbackJobId;
			Interrupted.Status = TEXT("failed");
			Interrupted.DestinationDiskDir = TestRoot / TEXT("Elsewhere");
			TestTrue(TEXT("wrote interrupted rollback report"), SaveJson(Interrupted, RollbackJobDir / TEXT("report.json")));
			TestTrue(TEXT("wrote rollback marker"), FFileHelper::SaveStringToFile(RollbackJobId, *(RollbackJobDir / TEXT("rollback/started.txt"))));
			TestTrue(TEXT("an interrupted rollback recorded elsewhere does not overlap"),
				FindInterruptedRollbackOverlap(ThisJob.Source, ThisJob.Destination, ThisJob.JobId).IsEmpty());
			Interrupted.DestinationDiskDir = GameDir / TEXT("Addon");
			TestTrue(TEXT("rewrote interrupted rollback report"), SaveJson(Interrupted, RollbackJobDir / TEXT("report.json")));
			TestEqual(TEXT("an interrupted rollback on a vanished mount is found through its recorded folder"),
				FindInterruptedRollbackOverlap(ThisJob.Source, ThisJob.Destination, ThisJob.JobId), RollbackJobId);
		}
	}

	// A -ini:Engine:[CoreRedirects] assignment on this process's command line is found even after the engine stripped [CoreRedirects]
	// from the Engine branch (it does that once it has read the redirects at startup).
	{
		const FString SavedCommandLine = FCommandLine::Get();
		ON_SCOPE_EXIT { FCommandLine::Set(*SavedCommandLine); };
		TArray<FRedirectPair> Redirects;
		FRedirectPair& Pair = Redirects.AddDefaulted_GetRef();
		Pair.OldRoot = TEXT("/Game/_AMR17CmdOld");
		Pair.NewRoot = TEXT("/Game/_AMR17CmdNew");
		FString Error;
		const bool bCleanBefore = CheckEngineConfigLayersForRedirectClears(Redirects, Error, true);
		// The engine reads "-ini:Engine:[CoreRedirects]:PackageRedirects=..." as a bare assignment that replaces entries ("-Key=" removes
		// one; there is no command-line array clear).
		FCommandLine::Set(*(SavedCommandLine + TEXT(" -ini:Engine:[CoreRedirects]:PackageRedirects=Replaced")));
		Error.Reset();
		TestFalse(TEXT("a command-line assignment of PackageRedirects refuses the move"), CheckEngineConfigLayersForRedirectClears(Redirects, Error, true));
		TestTrue(TEXT("the refusal names the command-line override"), Error.Contains(TEXT("command-line")));
		// The editor's own switch reaches neither the commandlet (fresh command line) nor the reopened editor.
		Error.Reset();
		TestEqual(TEXT("the editor's own command line is not checked"), CheckEngineConfigLayersForRedirectClears(Redirects, Error, false), bCleanBefore);
		FCommandLine::Set(*SavedCommandLine);
		Error.Reset();
		TestEqual(TEXT("without the switch the result is as before"), CheckEngineConfigLayersForRedirectClears(Redirects, Error, true), bCleanBefore);
	}

	// A later layer's -PackageRedirects line is read with Unreal's own parser and removes only an entry with exactly its value.
	{
		const FString Ours = TEXT("(OldName=\"/Game/Pack/...\",NewName=\"/Game/Moved/\",MatchWildcard=true)");
		TestEqual(TEXT("one removal is read"), ReadPackageRedirectRemovals(TEXT("[CoreRedirects]\n-PackageRedirects=") + Ours + TEXT("\n")), TArray<FString>{ Ours });
		TestEqual(TEXT("a // comment and spaces around the value are dropped"),
			ReadPackageRedirectRemovals(TEXT("[CoreRedirects]\r\n  -PackageRedirects =  ") + Ours + TEXT("  // undo\r\n")), TArray<FString>{ Ours });
		const TArray<FString> Spaced = ReadPackageRedirectRemovals(TEXT("[CoreRedirects]\n-PackageRedirects=(OldName=\"/Game/Pack/...\", NewName=\"/Game/Moved/\",MatchWildcard=true)\n"));
		TestTrue(TEXT("a value with an extra space is another value"), Spaced.Num() == 1 && !Spaced[0].Equals(Ours, ESearchCase::CaseSensitive));
		const TArray<FString> Split = ReadPackageRedirectRemovals(TEXT("[CoreRedirects]\n-PackageRedirects=(OldName=\"/Game/Pack/...\",\\\nNewName=\"/Game/Moved/\",MatchWildcard=true)\n"));
		TestTrue(TEXT("a value continued with a backslash is joined"), Split.Num() == 1 && Split[0].Contains(TEXT("NewName=")));
		TestEqual(TEXT("a value in braces may span lines"),
			ReadPackageRedirectRemovals(TEXT("[CoreRedirects]\n-PackageRedirects={(OldName=\"/Game/Pack/...\",\nNewName=\"/Game/Moved/\",MatchWildcard=true)}\n")).Num(), 1);
		TestEqual(TEXT("removals in other sections are ignored"), ReadPackageRedirectRemovals(TEXT("[Other]\n-PackageRedirects=") + Ours + TEXT("\n")).Num(), 0);
		TestEqual(TEXT("a file without removals has none"), ReadPackageRedirectRemovals(TEXT("[CoreRedirects]\n+PackageRedirects=") + Ours + TEXT("\n")).Num(), 0);
		TestEqual(TEXT("added values are read after the file's own removals"),
			ReadPackageRedirectValues(TEXT("[CoreRedirects]\n+PackageRedirects=(A)\n+PackageRedirects=") + Ours + TEXT("\n-PackageRedirects=(A)\n")), TArray<FString>{ Ours });

		// The value this move writes is stored as written, so a removal must repeat it exactly to erase it.
		const FString Line = MakeRedirectLine(TEXT("/Game/_AMR20RemOld"), TEXT("/Game/_AMR20RemNew"));
		TestEqual(TEXT("the written line is stored as written"), ReadPackageRedirectValues(TEXT("[CoreRedirects]\n") + Line + TEXT("\n")),
			TArray<FString>{ Line.Mid(Line.Find(TEXT("=")) + 1).TrimStartAndEnd() });
	}

	// Duplicate backslashes are collapsed before a \\?\ prefix (which turns off Win32's own clean-up); a UNC lead-in is kept.
	{
		TestEqual(TEXT("drive path"), CollapseDuplicateBackslashes(TEXT("D:\\Backups\\\\AssetMover\\Job")), FString(TEXT("D:\\Backups\\AssetMover\\Job")));
		TestEqual(TEXT("UNC path"), CollapseDuplicateBackslashes(TEXT("\\\\server\\share\\\\x")), FString(TEXT("\\\\server\\share\\x")));
		TestEqual(TEXT("clean path unchanged"), CollapseDuplicateBackslashes(TEXT("C:\\a\\b")), FString(TEXT("C:\\a\\b")));
	}

	// A v0.1.0 stage without times counts up to the report's last save before this version touched it; later saves (a refused
	// rollback) do not make it newer.
	{
		FAssetMoverReport Legacy = SafetyMakeReport(TEXT("R17Legacy-") + Tag, TEXT("/Game/_AMR17LegSrc"), TEXT("/Game/_AMR17LegDst"),
			TEXT("2026-01-01T09:00:00.000Z"), TEXT("done"), TEXT(""));
		SafetyFindStage(Legacy, TEXT("Move"))->StartedUtc.Reset();
		Legacy.UpdatedUtc = TEXT("2026-03-01T00:00:00.000Z");
		TestEqual(TEXT("without LegacyUpdatedUtc the last save is used"), GetContentChangedUtc(FString(), Legacy, true), FString(TEXT("2026-03-01T00:00:00.000Z")));
		Legacy.LegacyUpdatedUtc = TEXT("2026-01-01T09:45:00.000Z");
		TestEqual(TEXT("with LegacyUpdatedUtc the frozen last v0.1.0 save is used"), GetContentChangedUtc(FString(), Legacy, true), FString(TEXT("2026-01-01T09:45:00.000Z")));
	}

	// A Move this version ran that failed before moving anything (no move-started.txt) changed nothing; without the tracking flag
	// (an older version ran it) it still counts.
	{
		const FString JobDir = TestRoot / TEXT("MoveJob");
		TestTrue(TEXT("made move job folder"), Files.MakeDirectory(*JobDir, true));
		FAssetMoverReport Failed = SafetyMakeReport(TEXT("R19Move-") + Tag, TEXT("/Game/_AMR19MvSrc"), TEXT("/Game/_AMR19MvDst"),
			TEXT("2026-02-01T09:00:00.000Z"), TEXT("failed"), TEXT("2026-02-01T09:05:00.000Z"));
		TestTrue(TEXT("an untracked failed Move may have moved"), MayHaveMoved(JobDir, Failed));
		Failed.bTracksMoveStart = true;
		TestFalse(TEXT("a tracked failed Move without the marker moved nothing"), MayHaveMoved(JobDir, Failed));
		TestEqual(TEXT("and does not count as a content change"), GetContentChangedUtc(JobDir, Failed, true), Failed.StartedUtc);
		TestTrue(TEXT("wrote move-started.txt"), FFileHelper::SaveStringToFile(TEXT("job"), *(JobDir / TEXT("move-started.txt"))));
		TestTrue(TEXT("a tracked failed Move with the marker may have moved"), MayHaveMoved(JobDir, Failed));
		TestEqual(TEXT("and counts from its own times"), GetContentChangedUtc(JobDir, Failed, true), FString(TEXT("2026-02-01T09:05:00.000Z")));
	}

	// Each map's snapshot has its own flat folder, so a map under a folder named MapFiles never shares another map's parts; an
	// earlier version's nested snapshot is still found where it was taken.
	{
		FAssetMoverJob SnapJob;
		SnapJob.JobId = TEXT("R19Snap-") + Tag;
		SnapJob.Source = TEXT("/Game/_AMR19SnapSrc");
		SnapJob.Destination = TEXT("/Game/_AMR19SnapDst");
		const FString SnapJobDir = GetJobDirectory(SnapJob.JobId);
		ON_SCOPE_EXIT { Files.DeleteDirectory(*SnapJobDir, false, true); };
		FAssetMoverPipeline SnapPipeline(SnapJob, FAssetMoverRunOptions());
		const FString Parent = SnapPipeline.GetMapSnapshotDir(SnapJob.Destination + TEXT("/Maps/A"));
		const FString Nested = SnapPipeline.GetMapSnapshotDir(SnapJob.Destination + TEXT("/Maps/A/MapFiles/B"));
		TestEqual(TEXT("a map's snapshot folder is flat"), FPaths::GetCleanFilename(Parent), FString(TEXT("Maps~A")));
		TestFalse(TEXT("a map under a MapFiles folder is not inside another map's snapshot"), FPaths::IsUnderDirectory(Nested, Parent));
		TestTrue(TEXT("wrote an earlier version's nested snapshot"),
			FFileHelper::SaveStringToFile(SnapJob.Destination + TEXT("/Maps/A"), *(SnapJobDir / TEXT("snapshots/Maps/A/complete.txt"))));
		TestEqual(TEXT("an earlier version's snapshot is found where it was taken"),
			SnapPipeline.GetMapSnapshotDir(SnapJob.Destination + TEXT("/Maps/A")), SnapJobDir / TEXT("snapshots/Maps/A"));
	}

	// A job folder shows whether the job ran, even without its report.
	{
		const FString JobDir = TestRoot / TEXT("RanJob");
		TestTrue(TEXT("made job folder"), Files.MakeDirectory(*(JobDir / TEXT("logs")), true));
		TestTrue(TEXT("wrote job.json"), FFileHelper::SaveStringToFile(TEXT("{}"), *(JobDir / TEXT("job.json"))));
		TestTrue(TEXT("wrote launch marker"), FFileHelper::SaveStringToFile(TEXT("1"), *(JobDir / TEXT("window-ready"))));
		TestFalse(TEXT("job.json, logs and launch markers alone: never ran"), DidJobRun(JobDir));
		TestTrue(TEXT("wrote progress.json"), FFileHelper::SaveStringToFile(TEXT("{}"), *(JobDir / TEXT("progress.json"))));
		TestTrue(TEXT("progress.json without report.json: ran"), DidJobRun(JobDir));
		Files.Delete(*(JobDir / TEXT("progress.json")));
		TestTrue(TEXT("made snapshots folder"), Files.MakeDirectory(*(JobDir / TEXT("snapshots")), true));
		TestTrue(TEXT("a snapshots folder: ran"), DidJobRun(JobDir));
	}

	// A backup root pointed at content since the backup was made is never deleted by Cleanup.
	{
		TestTrue(TEXT("project Content is a content root"), [&]() { FString Root; return FindContentRootNesting(FPaths::ProjectContentDir() / TEXT("Some/Folder"), Root); }());
		TestTrue(TEXT("a folder holding Content counts"), [&]() { FString Root; return FindContentRootNesting(FPaths::ProjectDir(), Root); }());
		TestFalse(TEXT("the default backup folder is not content"), [&]() { FString Root; return FindContentRootNesting(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups/Job"), Root); }());
#if PLATFORM_UNIX || PLATFORM_MAC
		const FString ContentFolder = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir() / (TEXT("_AMR18Root_") + Tag));
		const FString LinkedRoot = TestRoot / TEXT("LinkedBackups");
		UAssetMoverSettings* Settings = GetMutableDefault<UAssetMoverSettings>();
		const FString SavedBackupSetting = Settings->BackupDirectory.Path;
		ON_SCOPE_EXIT
		{
			Settings->BackupDirectory.Path = SavedBackupSetting;
			Files.DeleteDirectory(*ContentFolder, false, true);
		};
		TestTrue(TEXT("made live content"), FFileHelper::SaveStringToFile(TEXT("live"), *(ContentFolder / TEXT("Art/Live.bin"))));
		if (TestEqual(TEXT("linked the backup root to content"), symlink(TCHAR_TO_UTF8(*ContentFolder), TCHAR_TO_UTF8(*LinkedRoot)), 0))
		{
			Settings->BackupDirectory.Path = LinkedRoot;
			FAssetMoverReport Report;
			Report.Job.JobId = TEXT("Art");
			Report.ProjectFile = GetProjectFileFull();
			Report.BackupDir = LinkedRoot / TEXT("Art");
			FString Reason;
			TestFalse(TEXT("a backup now inside content is not deletable"), IsBackupOwnedByCurrentProject(Report, Reason));
			TestTrue(TEXT("the refusal names the content folder"), Reason.Contains(TEXT("content folder")));
			TestTrue(TEXT("the live content is untouched"), Files.FileExists(*(ContentFolder / TEXT("Art/Live.bin"))));
		}
#endif
	}
	return true;
}

#endif
