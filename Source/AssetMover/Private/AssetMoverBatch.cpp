#include "AssetMoverBatch.h"

#include "AssetMoverLog.h"

namespace AssetMover
{
	int32 RunBatch(const FString& ManifestPath, const FString& ResumeId, FAssetMoverRunOptions Options)
	{
		const bool bResume = !ResumeId.IsEmpty();
		if (bResume && !IsValidJobId(ResumeId))
		{
			UE_LOG(LogAssetMover, Error, TEXT("Invalid batch ID '%s'."), *ResumeId);
			return 1;
		}
		FAssetMoverBatchProgress Progress;
		Progress.BatchId = bResume ? ResumeId : MakeJobId();
		const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Batches")) / Progress.BatchId;
		const FString StoredManifest = Directory / TEXT("batch.json");
		const FString ProgressPath = Directory / TEXT("progress.json");

		FAssetMoverBatch Batch;
		if (!LoadJson(Batch, bResume ? StoredManifest : ManifestPath) || Batch.Jobs.IsEmpty()
			|| (Batch.WarningPolicy != TEXT("stop") && Batch.WarningPolicy != TEXT("continue")))
		{
			UE_LOG(LogAssetMover, Error, TEXT("The batch needs at least one job and warningPolicy must be 'stop' or 'continue'."));
			return 1;
		}
		for (FAssetMoverJob& Job : Batch.Jobs)
		{
			FString Error;
			if (!ValidateMove(Job.Source, Job.Destination, Error) || (Job.bReplaceExisting && !Job.bBackup))
			{
				UE_LOG(LogAssetMover, Error, TEXT("Invalid batch job %s -> %s. %s"), *Job.Source, *Job.Destination,
					Error.IsEmpty() ? TEXT("Replace requires a backup.") : *Error);
				return 1;
			}
			Job.WaitForPid = 0;
			Job.bRelaunchEditor = false;
			Job.RequestedBy = TEXT("batch");
			if (!bResume)
			{
				Job.JobId = MakeJobId();
				Job.CreatedUtc = UtcNow();
				FAssetMoverBatchItem& Item = Progress.Items.AddDefaulted_GetRef();
				Item.JobId = Job.JobId;
				Item.ReportPath = GetJobDirectory(Job.JobId) / TEXT("report.json");
			}
		}

		auto SaveProgress = [&]()
		{
			if (!SaveJson(Progress, ProgressPath))
			{
				UE_LOG(LogAssetMover, Error, TEXT("Could not commit batch progress at %s."), *ProgressPath);
				return false;
			}
			return true;
		};
		if (bResume)
		{
			if (!LoadJson(Progress, ProgressPath) || Progress.BatchId != ResumeId || Progress.Items.Num() != Batch.Jobs.Num()
				|| Progress.NextJob < 0 || Progress.NextJob > Batch.Jobs.Num())
			{
				UE_LOG(LogAssetMover, Error, TEXT("Invalid batch checkpoint at %s."), *ProgressPath);
				return 1;
			}
			for (int32 Index = 0; Index < Batch.Jobs.Num(); ++Index)
			{
				if (!IsValidJobId(Batch.Jobs[Index].JobId))
				{
					UE_LOG(LogAssetMover, Error, TEXT("Invalid batch job ID in manifest."));
					return 1;
				}
				if (Batch.Jobs[Index].JobId != Progress.Items[Index].JobId)
				{
					// Recover cleanly if a previous run died right after updating batch.json for a rolled-back slot
					// and before saving progress.json.
					FAssetMoverReport RolledBackReport;
					if (Index == Progress.NextJob
						&& LoadJson(RolledBackReport, GetJobDirectory(Progress.Items[Index].JobId) / TEXT("report.json"))
						&& RolledBackReport.Status == TEXT("rolled_back"))
					{
						Progress.Items[Index].JobId = Batch.Jobs[Index].JobId;
						Progress.Items[Index].ReportPath = GetJobDirectory(Batch.Jobs[Index].JobId) / TEXT("report.json");
						if (!SaveProgress())
						{
							return 1;
						}
					}
					else
					{
						UE_LOG(LogAssetMover, Error, TEXT("Batch job IDs do not match the checkpoint."));
						return 1;
					}
				}
			}
		}
		else if (!SaveJson(Batch, StoredManifest) || !SaveProgress())
		{
			UE_LOG(LogAssetMover, Error, TEXT("Could not write the batch at %s."), *Directory);
			return 1;
		}
		UE_LOG(LogAssetMover, Display, TEXT("Asset Mover batch %s. Progress: %s"), *Progress.BatchId, *ProgressPath);

		for (int32 Index = Progress.NextJob; Index < Batch.Jobs.Num(); ++Index)
		{
			FAssetMoverBatchItem& Item = Progress.Items[Index];
			FAssetMoverJob& Job = Batch.Jobs[Index];
			// If this batch slot was rolled back out of band, start a fresh job ID so -ResumeBatch can make progress.
			FAssetMoverReport ExistingReport;
			if (LoadJson(ExistingReport, GetJobDirectory(Job.JobId) / TEXT("report.json")) && ExistingReport.Status == TEXT("rolled_back"))
			{
				const FString RolledBackId = Job.JobId;
				Job.JobId = MakeJobId();
				Job.CreatedUtc = UtcNow();
				Item.JobId = Job.JobId;
				Item.ReportPath = GetJobDirectory(Job.JobId) / TEXT("report.json");
				UE_LOG(LogAssetMover, Display, TEXT("Batch job %s was rolled back; retrying %s -> %s as new job %s."),
					*RolledBackId, *Job.Source, *Job.Destination, *Job.JobId);
				if (!SaveJson(Batch, StoredManifest))
				{
					UE_LOG(LogAssetMover, Error, TEXT("Could not update batch manifest %s."), *StoredManifest);
					return 1;
				}
			}
			Progress.Status = TEXT("running");
			Item.Status = TEXT("running");
			if (!SaveProgress())
			{
				return 1;
			}
			FAssetMoverPipeline Pipeline(Job, Options);
			const int32 Result = Pipeline.Run();
			const FAssetMoverReport& Report = Pipeline.GetReport();
			Item.Status = Report.Status.IsEmpty() ? TEXT("failed") : Report.Status;
			if (Result != 0 || Item.Status == TEXT("rolled_back"))
			{
				Progress.Status = TEXT("failed");
				SaveProgress();
				return 1;
			}
			Progress.NextJob = Index + 1;
			if (Item.Status == TEXT("succeeded_with_warnings") && Batch.WarningPolicy == TEXT("stop"))
			{
				Progress.Status = TEXT("paused_on_warnings");
				SaveProgress();
				UE_LOG(LogAssetMover, Warning, TEXT("Batch paused on job %s warnings. Use -ResumeBatch=%s after reviewing the report."), *Item.JobId, *Progress.BatchId);
				return 1;
			}
			if (!SaveProgress())
			{
				return 1;
			}
			if (!Job.bDryRun)
			{
				Options.BatchRedirects.Append(GetRedirectsForMove(Job.Source, Job.Destination));
			}
		}
		Progress.Status = Progress.Items.ContainsByPredicate([](const FAssetMoverBatchItem& Item)
			{ return Item.Status == TEXT("succeeded_with_warnings"); }) ? TEXT("succeeded_with_warnings") : TEXT("succeeded");
		return SaveProgress() ? 0 : 1;
	}
}
