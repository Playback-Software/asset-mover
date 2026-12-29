#include "AssetMoverCommandlet.h"

#include "AssetMoverBatch.h"
#include "AssetMoverCore.h"
#include "AssetMoverLog.h"
#include "AssetMoverPipeline.h"
#include "AssetMoverProgressWindow.h"
#include "AssetMoverSettings.h"
#include "AssetMoverTypes.h"
#include "AssetMoverWorker.h"
#include "Algo/AllOf.h"
#include "HAL/CriticalSection.h"
#include "Misc/Parse.h"

#if PLATFORM_LINUX
#include <signal.h>
#endif

namespace
{
	void PrintUsage()
	{
		UE_LOG(LogAssetMover, Display, TEXT("Usage:"));
		UE_LOG(LogAssetMover, Display, TEXT("  -run=AssetMover -Source=/Game/Pack -Destination=/Game/ThirdParty/Pack [-Replace] [-NoBackup] [-DryRun | -Preview] [-Relaunch] [-VerifyProcesses=2] [-IgnoreRunningEditors]"));
		UE_LOG(LogAssetMover, Display, TEXT("  -run=AssetMover -Job=<path to job.json>   or   -Resume=<JobId> [-Retry | -RetryPackages=<path,path> | -Rollback]"));
		UE_LOG(LogAssetMover, Display, TEXT("  -run=AssetMover -Batch=<manifest.json>   or   -ResumeBatch=<BatchId>"));
		UE_LOG(LogAssetMover, Display, TEXT("  -WorkerStallMinutes=N overrides the project worker idle limit for this run (1 to 1440 minutes, default 30)."));
		UE_LOG(LogAssetMover, Display, TEXT("  Add -Gui to a move or -Resume to show a progress window (people); leave it out for a console-only run (scripts and agents)."));
		UE_LOG(LogAssetMover, Display, TEXT("  -run=AssetMover -ScanOrphans [-Quarantine] [-IgnoreRunningEditors]"));
	}

	int32 RunOrphanScan(bool bQuarantine, bool bIgnoreRunningEditors)
	{
		const TArray<AssetMover::FOrphanGroup> Groups = AssetMover::FindOrphanedExternalFiles(false);
		int32 Files = 0;
		int64 Bytes = 0;
		for (const AssetMover::FOrphanGroup& Group : Groups)
		{
			Files += Group.Files;
			Bytes += Group.Bytes;
			UE_LOG(LogAssetMover, Display, TEXT("Orphaned: %s (%d files, %.1f MB)"), *Group.Directory, Group.Files, Group.Bytes / 1048576.0);
		}
		UE_LOG(LogAssetMover, Display, TEXT("%d orphaned actor/object files in %d folders (%.1f MB)."), Files, Groups.Num(), Bytes / 1048576.0);

		if (!bQuarantine || Groups.IsEmpty())
		{
			return 0;
		}
		if (AssetMover::IsAnyEditorRunning(nullptr, bIgnoreRunningEditors))
		{
			UE_LOG(LogAssetMover, Error, TEXT("An Unreal Editor is running. Close it before quarantining, or use Tools > Asset Mover in that editor."));
			return 1;
		}

		TArray<FString> Directories;
		for (const AssetMover::FOrphanGroup& Group : Groups)
		{
			Directories.Add(Group.Directory);
		}
		FString QuarantineDir;
		FString Error;
		const bool bOk = AssetMover::QuarantineDirectories(Directories, TEXT("Command-line orphan scan"), QuarantineDir, Error);
		UE_LOG(LogAssetMover, Display, TEXT("Moved to %s"), *QuarantineDir);
		if (!bOk)
		{
			UE_LOG(LogAssetMover, Error, TEXT("Some folders were not moved: %s"), *Error);
		}
		return bOk ? 0 : 1;
	}
}

UAssetMoverCommandlet::UAssetMoverCommandlet()
{
	IsClient = false;
	IsServer = false;
	IsEditor = true;
	LogToConsole = true;
	ShowErrorCount = true;
	UseCommandletResultAsExitCode = true;
}

int32 UAssetMoverCommandlet::Main(const FString& Params)
{
	const TCHAR* Command = *Params;
	FAssetMoverRunOptions Options;
	Options.bIgnoreRunningEditors = FParse::Param(Command, TEXT("IgnoreRunningEditors"));
	Options.bPreview = FParse::Param(Command, TEXT("Preview"));
	const bool bDryRun = FParse::Param(Command, TEXT("DryRun"));

	FString WorkerMode;
	if (FParse::Value(Command, TEXT("Worker="), WorkerMode))
	{
		if (bDryRun || Options.bPreview)
		{
			UE_LOG(LogAssetMover, Error, TEXT("Worker runs cannot be combined with -DryRun or -Preview."));
			return 1;
		}
		FString ListPath, ReportPath, ProgressPath, ScanRoot, Snapshot;
		FParse::Value(Command, TEXT("List="), ListPath);
		FParse::Value(Command, TEXT("Report="), ReportPath);
		FParse::Value(Command, TEXT("Progress="), ProgressPath);
		FParse::Value(Command, TEXT("ScanRoot="), ScanRoot);
		FParse::Value(Command, TEXT("Snapshot="), Snapshot);
		return AssetMover::RunWorker(WorkerMode, ListPath, ReportPath, ProgressPath, ScanRoot, Snapshot);
	}

	Options.WorkerStallMinutes = GetDefault<UAssetMoverSettings>()->WorkerStallMinutes;
	// Parse a whole switch so a malformed or overflowing value cannot silently shorten a run.
	const TCHAR* Cursor = Command;
	FString Token;
	while (FParse::Token(Cursor, Token, false))
	{
		if (Token.Equals(TEXT("-WorkerStallMinutes"), ESearchCase::IgnoreCase))
		{
			Options.WorkerStallMinutes = 0;
			break;
		}
		if (Token.RemoveFromStart(TEXT("-WorkerStallMinutes="), ESearchCase::IgnoreCase))
		{
			Token = Token.TrimQuotes();
			Options.WorkerStallMinutes = Token.Len() <= 4 && Algo::AllOf(Token, [](TCHAR C) { return FChar::IsDigit(C); })
				? FCString::Atoi(*Token) : 0;
			break;
		}
	}
	if (Options.WorkerStallMinutes < 1 || Options.WorkerStallMinutes > 1440)
	{
		UE_LOG(LogAssetMover, Error, TEXT("WorkerStallMinutes must be a whole number from 1 to 1440. Use -WorkerStallMinutes=30 for the default."));
		return 1;
	}

	// A run started from another run's window (Resume, Restore from backup) waits for that process to let go of the
	// project lock.
	int64 AfterPid = 0;
	if (FParse::Value(Command, TEXT("AfterPid="), AfterPid) && AfterPid > 0 && AfterPid <= static_cast<int64>(MAX_uint32))
	{
		const uint32 PreviousPid = static_cast<uint32>(AfterPid);
		const double Start = FPlatformTime::Seconds();
		double ExitingSince = -1.0;
		bool bTerminated = false;
		for (;;)
		{
			const AssetMover::EProcessState State = AssetMover::GetProcessState(PreviousPid);
			if (State == AssetMover::EProcessState::Gone)
			{
				break;
			}
			const double Elapsed = FPlatformTime::Seconds() - Start;
			if (State == AssetMover::EProcessState::Exiting)
			{
				if (ExitingSince < 0.0)
				{
					ExitingSince = Elapsed;
				}
				else if (!bTerminated && Elapsed - ExitingSince >= 10.0)
				{
					bTerminated = true;
					FProcHandle Previous = FPlatformProcess::OpenProcess(PreviousPid);
					if (Previous.IsValid())
					{
						FPlatformProcess::TerminateProc(Previous);
						FPlatformProcess::CloseProc(Previous);
					}
#if PLATFORM_LINUX
					FPlatformProcess::Sleep(1.0f);
					if (AssetMover::GetProcessState(PreviousPid) != AssetMover::EProcessState::Gone)
					{
						kill(static_cast<pid_t>(PreviousPid), SIGKILL);
					}
#endif
				}
			}
			if (Elapsed >= 120.0)
			{
				UE_LOG(LogAssetMover, Error, TEXT("Previous Asset Mover process %u did not exit within 120 seconds; aborting to avoid overlapping runs."), PreviousPid);
				return 1;
			}
			FPlatformProcess::Sleep(0.25f);
		}
	}

	// Peek at the job directory (only when inside this project's Jobs store) so a lock failure can signal StartRun.
	FString LockJobDir;
	{
		FString PeekJobPath, PeekResumeId;
		if (FParse::Value(Command, TEXT("Job="), PeekJobPath) && !PeekJobPath.IsEmpty())
		{
			const FString CandidateDir = FPaths::ConvertRelativePathToFull(FPaths::GetPath(PeekJobPath));
			if (FPaths::IsUnderDirectory(CandidateDir, AssetMover::GetJobsDirectory()))
			{
				LockJobDir = CandidateDir;
			}
		}
		else if (FParse::Value(Command, TEXT("Resume="), PeekResumeId) && AssetMover::IsValidJobId(PeekResumeId))
		{
			LockJobDir = AssetMover::GetJobDirectory(PeekResumeId);
		}
	}

	TUniquePtr<FSystemWideCriticalSection> ProjectLock = MakeUnique<FSystemWideCriticalSection>(
		AssetMover::GetProjectLockName(), FTimespan::FromSeconds(AfterPid > 0 ? 30.0 : 0.0));
	if (!ProjectLock->IsValid())
	{
		const FString LockError = TEXT("Could not lock this project for Asset Mover. Another job or commandlet may be running.");
		UE_LOG(LogAssetMover, Error, TEXT("%s"), *LockError);
		if (!LockJobDir.IsEmpty())
		{
			AssetMover::WriteTextAtomically(LockJobDir / TEXT("lock-failed"), LockError);
		}
		return 1;
	}

	if (FParse::Param(Command, TEXT("ScanOrphans")))
	{
		const bool bQuarantine = FParse::Param(Command, TEXT("Quarantine"));
		if ((bDryRun || Options.bPreview) && bQuarantine)
		{
			UE_LOG(LogAssetMover, Error, TEXT("Cannot quarantine files with -DryRun or -Preview. Omit -Quarantine to scan without moving files."));
			return 1;
		}
		return RunOrphanScan(bQuarantine, Options.bIgnoreRunningEditors);
	}
	FParse::Value(Command, TEXT("VerifyProcesses="), Options.VerifyProcesses);
	if (Options.VerifyProcesses < 1 || Options.VerifyProcesses > 4)
	{
		UE_LOG(LogAssetMover, Error, TEXT("-VerifyProcesses must be between 1 and 4."));
		return 1;
	}

	Options.bRollback = FParse::Param(Command, TEXT("Rollback"));
	FString RetryList;
	if (FParse::Value(Command, TEXT("RetryPackages="), RetryList, /*bShouldStopOnSeparator=*/false))
	{
		RetryList.ParseIntoArray(Options.RetryPackages, TEXT(","), true);
		if (Options.RetryPackages.IsEmpty())
		{
			UE_LOG(LogAssetMover, Error, TEXT("-RetryPackages requires one or more package paths."));
			return 1;
		}
	}
	Options.bRetry = FParse::Param(Command, TEXT("Retry")) || !Options.RetryPackages.IsEmpty();

	FString BatchPath, BatchId;
	const bool bBatch = FParse::Value(Command, TEXT("Batch="), BatchPath);
	const bool bResumeBatch = FParse::Value(Command, TEXT("ResumeBatch="), BatchId);
	if (bBatch || bResumeBatch)
	{
		if (bDryRun)
		{
			UE_LOG(LogAssetMover, Error, TEXT("-DryRun is not supported with -Batch or -ResumeBatch. Set bDryRun on jobs in the manifest or run a single move with -DryRun."));
			return 1;
		}
		if ((bBatch && bResumeBatch) || Options.bRetry || Options.bRollback || Options.bPreview
			|| (bBatch && BatchPath.IsEmpty()) || (bResumeBatch && BatchId.IsEmpty()))
		{
			PrintUsage();
			return 1;
		}
		return AssetMover::RunBatch(BatchPath, BatchId, Options);
	}

	FAssetMoverJob Job;
	FString JobPath;
	FString ResumeId;
	if (Options.bRetry && Options.bRollback)
	{
		UE_LOG(LogAssetMover, Error, TEXT("Retry and rollback are separate operations."));
		return 1;
	}
	if (FParse::Value(Command, TEXT("Job="), JobPath) || FParse::Value(Command, TEXT("Resume="), ResumeId))
	{
		if (bDryRun)
		{
			UE_LOG(LogAssetMover, Error, TEXT("-DryRun is only supported for a new move (-Source=... -Destination=...), not with -Job, -Resume, -Retry or -Rollback."));
			return 1;
		}
		if (Options.bPreview)
		{
			UE_LOG(LogAssetMover, Error, TEXT("Preview requires a source and destination for a new move."));
			return 1;
		}
		if (JobPath.IsEmpty())
		{
			if (!AssetMover::IsValidJobId(ResumeId))
			{
				UE_LOG(LogAssetMover, Error, TEXT("Invalid job ID '%s'."), *ResumeId);
				return 1;
			}
			JobPath = AssetMover::GetJobDirectory(ResumeId) / TEXT("job.json");
		}
		if (!AssetMover::LoadJson(Job, JobPath))
		{
			UE_LOG(LogAssetMover, Error, TEXT("Could not read the job file %s."), *JobPath);
			return 1;
		}
		if (!ResumeId.IsEmpty())
		{
			if (!Job.JobId.Equals(ResumeId, PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive))
			{
				UE_LOG(LogAssetMover, Error, TEXT("The job ID in %s does not match -Resume=%s."), *JobPath, *ResumeId);
				return 1;
			}
			// The editor that started the job is long gone; only -WaitForPid names one to wait for now.
			Job.WaitForPid = 0;
			Job.bRelaunchEditor = FParse::Param(Command, TEXT("Relaunch"));
		}
	}
	else if (Options.bRetry || Options.bRollback)
	{
		UE_LOG(LogAssetMover, Error, TEXT("Recovery requires an existing job: add -Resume=<JobId>."));
		PrintUsage();
		return 1;
	}
	else
	{
		FParse::Value(Command, TEXT("Source="), Job.Source);
		FParse::Value(Command, TEXT("Destination="), Job.Destination);
		if (Job.Source.IsEmpty() || Job.Destination.IsEmpty())
		{
			PrintUsage();
			return 1;
		}
		Job.bReplaceExisting = Options.bPreview || FParse::Param(Command, TEXT("Replace"));
		Job.bBackup = GetDefault<UAssetMoverSettings>()->bBackupBeforeMove && !FParse::Param(Command, TEXT("NoBackup"));
		Job.bDryRun = Options.bPreview || bDryRun;
		Job.bRelaunchEditor = FParse::Param(Command, TEXT("Relaunch"));
		Job.RequestedBy = TEXT("commandline");
	}

	int64 WaitForPid = 0;
	if (FParse::Value(Command, TEXT("WaitForPid="), WaitForPid))
	{
		Job.WaitForPid = (WaitForPid > 0 && WaitForPid <= static_cast<int64>(MAX_uint32)) ? WaitForPid : 0;
	}
	Job.Source = AssetMover::NormalizeContentPath(Job.Source);
	Job.Destination = AssetMover::NormalizeContentPath(Job.Destination);
	if (Job.JobId.IsEmpty())
	{
		Job.JobId = AssetMover::MakeJobId();
	}
	if (!AssetMover::IsValidJobId(Job.JobId))
	{
		UE_LOG(LogAssetMover, Error, TEXT("Invalid job ID '%s'."), *Job.JobId);
		return 1;
	}
	const FString JobDir = AssetMover::GetJobDirectory(Job.JobId);
	IFileManager::Get().MakeDirectory(*(JobDir / TEXT("logs")), true);
	IFileManager::Get().Delete(*(JobDir / TEXT("lock-failed")), false, true, true);
	// Respect a cancel marker written by the launching editor while this process was starting up.
	const FString CancelPath = JobDir / FString::Printf(TEXT("launch-cancelled-%u"), FPlatformProcess::GetCurrentProcessId());
	if (Job.WaitForPid > 0 && FPaths::FileExists(CancelPath))
	{
		UE_LOG(LogAssetMover, Display, TEXT("Asset Mover job %s was cancelled from the editor before acquiring the lock."), *Job.JobId);
		return 1;
	}
	if (!AssetMover::WriteTextAtomically(JobDir / TEXT("lock-acquired"), FString::Printf(TEXT("%u"), FPlatformProcess::GetCurrentProcessId()))
		&& Job.WaitForPid > 0)
	{
		UE_LOG(LogAssetMover, Error, TEXT("Could not write lock-acquired marker in %s."), *JobDir);
		return 1;
	}

	// The window is for people. Without -Gui (scripts, agents, CI) nothing is drawn and nothing waits for a click.
	TSharedPtr<FAssetMoverProgressWindow> Window;
	if (FParse::Param(Command, TEXT("Gui")))
	{
		IFileManager::Get().Delete(*(JobDir / TEXT("window-ready")), false, true, true);
		IFileManager::Get().Delete(*(JobDir / TEXT("window-failed")), false, true, true);
		FString WindowError;
		Window = FAssetMoverProgressWindow::Create(Job.JobId, Options.bRollback ? TEXT("rollback") : TEXT("move"), Job, WindowError);
		if (!Window)
		{
			UE_LOG(LogAssetMover, Warning, TEXT("Could not open the progress window: %s"), *WindowError);
			FFileHelper::SaveStringToFile(WindowError, *(JobDir / TEXT("window-failed")));
			if (Job.WaitForPid > 0)
			{
				// An editor is waiting to hear the window is up before it closes. It starts the run again with a
				// console instead, so stop here before anything has changed.
				return 1;
			}
		}
	}

	FAssetMoverPipeline Pipeline(Job, Options, Window.Get());
	const int32 ExitCode = Pipeline.Run();
	if (Window)
	{
		Window->Close();
	}

	// The person chose to resume or restore in the window: release the project lock first, then start the follow-up.
	// If launching the follow-up fails, reopen the editor so the person is not left with no window and no editor.
	const EAssetMoverFollowUp FollowUp = Pipeline.GetFollowUp();
	if (FollowUp != EAssetMoverFollowUp::None)
	{
		ProjectLock.Reset();
		const bool bResume = FollowUp == EAssetMoverFollowUp::Resume;
		const FString Arguments = FString::Printf(TEXT("-Resume=%s%s -AfterPid=%u -WorkerStallMinutes=%d%s%s"), *Job.JobId, bResume ? TEXT("") : TEXT(" -Rollback"),
			FPlatformProcess::GetCurrentProcessId(), Options.WorkerStallMinutes, Job.bRelaunchEditor ? TEXT(" -Relaunch") : TEXT(""),
			Options.bIgnoreRunningEditors ? TEXT(" -IgnoreRunningEditors") : TEXT(""));
		const FString LogName = FString::Printf(TEXT("%s-%s.log"), bResume ? TEXT("resume") : TEXT("rollback"), *FDateTime::UtcNow().ToString(TEXT("%Y%m%d-%H%M%S")));
		uint32 ProcessId = 0;
		FProcHandle Process;
		FString Error;
		if (AssetMover::LaunchRun(Job.JobId, Arguments, true, LogName, ProcessId, Process, Error))
		{
			FPlatformProcess::CloseProc(Process);
		}
		else
		{
			UE_LOG(LogAssetMover, Error, TEXT("%s"), *Error);
			if (Job.bRelaunchEditor && !Pipeline.IsUnsafeToRelaunch())
			{
				const FString Editor = AssetMover::GetEditorExecutable();
				const FString EditorArgs = FString::Printf(TEXT("\"%s\""), *AssetMover::GetProjectFileFull());
				FProcHandle EditorProc = FPlatformProcess::CreateProc(*Editor, *EditorArgs, true, false, false, nullptr, 0, nullptr, nullptr);
				if (EditorProc.IsValid())
				{
					FPlatformProcess::CloseProc(EditorProc);
				}
			}
		}
	}
	return ExitCode;
}
