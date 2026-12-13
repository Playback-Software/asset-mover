#include "AssetMoverEditor.h"
#include "AssetMoverCore.h"
#include "AssetMoverLog.h"
#include "HAL/CriticalSection.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Parse.h"
#include "Modules/ModuleManager.h"
#include "Serialization/DeferredMessageLog.h"

DEFINE_LOG_CATEGORY(LogAssetMover);

class FAssetMoverModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		// The commandlet needs no editor UI; menus, notices and map cleanup are for interactive sessions only.
		if (!IsRunningCommandlet() && GIsEditor)
		{
			FSystemWideCriticalSection ProjectLock(AssetMover::GetProjectLockName(), FTimespan::FromSeconds(3));
			if (ProjectLock.IsValid())
			{
				Editor = MakeUnique<FAssetMoverEditor>();
				Editor->Startup();
			}
			else
			{
				UE_LOG(LogAssetMover, Error, TEXT("Asset Mover has locked this project. Reopen it after the current job finishes."));
				FPlatformMisc::RequestExit(false, TEXT("Asset Mover project lock"));
			}
		}

		// In a job's child processes, print the loader's deferred messages before the process ends. They report
		// objects the loader could not create (for example an actor whose class is in a disabled plugin), and
		// ResavePackages never prints them, so the map resave would save without those objects while its log, which
		// the job reads to decide whether to keep the resave, looked clean.
		if (IsRunningCommandlet() && FParse::Param(FCommandLine::Get(), TEXT("AssetMoverChild")))
		{
			CommandletPostMainHandle = FCoreDelegates::OnCommandletPostMain.AddStatic(&FDeferredMessageLog::Flush);
		}
	}

	virtual void ShutdownModule() override
	{
		if (CommandletPostMainHandle.IsValid())
		{
			FCoreDelegates::OnCommandletPostMain.Remove(CommandletPostMainHandle);
			CommandletPostMainHandle.Reset();
		}
		if (Editor)
		{
			Editor->Shutdown();
			Editor.Reset();
		}
	}

private:
	TUniquePtr<FAssetMoverEditor> Editor;
	FDelegateHandle CommandletPostMainHandle;
};

IMPLEMENT_MODULE(FAssetMoverModule, AssetMover)
