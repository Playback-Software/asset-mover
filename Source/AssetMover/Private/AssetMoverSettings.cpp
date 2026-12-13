#include "AssetMoverSettings.h"

#include "AssetMoverCore.h"
#include "Misc/Paths.h"

UAssetMoverSettings::UAssetMoverSettings()
{
	CategoryName = TEXT("Plugins");
	DestinationRoot = TEXT("/Game/ThirdParty");
}

UAssetMoverUserSettings::UAssetMoverUserSettings()
{
	CategoryName = TEXT("Plugins");
}

FString UAssetMoverSettings::GetDestinationRoot() const
{
	const FString Root = AssetMover::NormalizeContentPath(DestinationRoot);
	return Root.Len() > 1 ? Root : FString(TEXT("/Game/ThirdParty"));
}

FString UAssetMoverSettings::GetBackupDirectory() const
{
	if (!BackupDirectory.Path.TrimStartAndEnd().IsEmpty())
	{
		FString Path = BackupDirectory.Path.TrimStartAndEnd();
		if (FPaths::IsRelative(Path))
		{
			Path = FPaths::ProjectDir() / Path;
		}
		return FPaths::ConvertRelativePathToFull(Path);
	}
	return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups"));
}
