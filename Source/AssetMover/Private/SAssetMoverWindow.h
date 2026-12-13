#pragma once

#include "CoreMinimal.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SCompoundWidget.h"

class SAssetMoverMovePanel;
class SAssetMoverHistoryPanel;
class SAssetMoverCleanupPanel;
class SWidgetSwitcher;

enum class EAssetMoverPage : uint8
{
	Move,
	History,
	Cleanup,
};

/**
 * The editor's Asset Mover tab (Tools > Asset Mover): set up a move and check it, see past moves and resume or restore
 * them, and clean up leftover actor files, quarantines and backups.
 */
class SAssetMoverWindow : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SAssetMoverWindow) {}
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);

	void ShowPage(EAssetMoverPage Page);
	/** Opens the Move page with this folder to move. */
	void ShowMove(const FString& SourcePath, const FString& Destination = FString());
	/** Opens the History page with this job selected. */
	void ShowJob(const FString& JobId);

private:
	EAssetMoverPage Page = EAssetMoverPage::Move;
	TSharedPtr<SAssetMoverMovePanel> MovePanel;
	TSharedPtr<SAssetMoverHistoryPanel> HistoryPanel;
	TSharedPtr<SAssetMoverCleanupPanel> CleanupPanel;
};
