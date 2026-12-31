#include "SAssetMoverWindow.h"

#include "AssetMoverCore.h"
#include "AssetMoverEditor.h"
#include "AssetMoverPipeline.h"
#include "AssetMoverPortability.h"
#include "AssetMoverSettings.h"
#include "AssetMoverText.h"
#include "AssetMoverTypes.h"
#include "AssetMoverUpdateReview.h"
#include "AssetMoverWidgets.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ContentBrowserModule.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/CriticalSection.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "IContentBrowserSingleton.h"
#include "Misc/FileHelper.h"
#include "Misc/MessageDialog.h"
#include "Misc/ScopedSlowTask.h"
#include "Misc/PackageName.h"
#include "Styling/AppStyle.h"
#include "Styling/StyleColors.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SHyperlink.h"
#include "Widgets/Input/SSegmentedControl.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SSeparator.h"
#include "Widgets/Layout/SSplitter.h"
#include "Widgets/Layout/SWidgetSwitcher.h"
#include "Widgets/Layout/SWrapBox.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "AssetMover"

using AssetMover::Widgets::AsText;

namespace
{
	/** The backup folder, relative to the project when it is inside it, so it fits on one line. */
	FString GetShownBackupDirectory()
	{
		FString Directory = GetDefault<UAssetMoverSettings>()->GetBackupDirectory();
		const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
		if (FPaths::IsUnderDirectory(Directory, ProjectDir))
		{
			FPaths::MakePathRelativeTo(Directory, *ProjectDir);
		}
		return Directory;
	}

	FString FormatWhen(const FString& Utc)
	{
		FDateTime When;
		if (Utc.IsEmpty() || !FDateTime::ParseIso8601(*Utc, When))
		{
			return FString();
		}
		return FText::AsDateTime(When, EDateTimeStyle::Medium, EDateTimeStyle::Short).ToString();
	}

	FString FormatDuration(const FString& FromUtc, const FString& ToUtc)
	{
		FDateTime From, To;
		if (!FDateTime::ParseIso8601(*FromUtc, From) || !FDateTime::ParseIso8601(*ToUtc, To) || To < From)
		{
			return FString();
		}
		const int32 Minutes = FMath::RoundToInt((To - From).GetTotalMinutes());
		return Minutes < 1 ? FString(TEXT("under a minute")) : Minutes < 120 ? FString::Printf(TEXT("%d min"), Minutes)
			: FString::Printf(TEXT("%d h %d min"), Minutes / 60, Minutes % 60);
	}

	void NotifyDone(const FString& Text, SNotificationItem::ECompletionState State)
	{
		FNotificationInfo Info(AsText(Text));
		Info.ExpireDuration = State == SNotificationItem::CS_Fail ? 12.f : 6.f;
		Info.bUseLargeFont = false;
		if (TSharedPtr<SNotificationItem> Item = FSlateNotificationManager::Get().AddNotification(Info))
		{
			Item->SetCompletionState(State);
		}
	}

	TSharedRef<SWidget> MakeSectionTitle(const FString& Title)
	{
		return SNew(STextBlock)
			.Font(FCoreStyle::GetDefaultFontStyle("Bold", 11))
			.Text(AsText(Title));
	}

	TSharedRef<SWidget> MakeHint(const TAttribute<FText>& Text)
	{
		return SNew(STextBlock)
			.AutoWrapText(true)
			.ColorAndOpacity(FSlateColor::UseSubduedForeground())
			.Text(Text);
	}

	TSharedRef<SWidget> MakeButton(const FString& Label, TFunction<void()> OnClick, bool bPrimary = false,
		TAttribute<bool> IsEnabled = true, const FString& ToolTip = FString())
	{
		return SNew(SButton)
			.ButtonStyle(FAppStyle::Get(), bPrimary ? "PrimaryButton" : "Button")
			.ContentPadding(FMargin(10.f, 4.f))
			.IsEnabled(IsEnabled)
			.ToolTipText(AsText(ToolTip))
			.OnClicked_Lambda([OnClick]() { OnClick(); return FReply::Handled(); })
			[
				SNew(STextBlock).Text(AsText(Label))
			];
	}

	/** A content folder picker in a drop-down, for the Browse buttons. */
	TSharedRef<SWidget> MakeFolderBrowser(TFunction<FString()> GetPath, TFunction<void(const FString&)> OnPicked)
	{
		return SNew(SComboButton)
			.ButtonContent()[ SNew(STextBlock).Text(LOCTEXT("Browse", "Browse...")) ]
			.OnGetMenuContent_Lambda([GetPath, OnPicked]()
			{
				FPathPickerConfig Config;
				Config.DefaultPath = GetPath();
				Config.bAddDefaultPath = false;
				Config.bAllowContextMenu = false;
				Config.bAllowReadOnlyFolders = false;
				Config.bFocusSearchBoxWhenOpened = true;
				Config.OnPathSelected = FOnPathSelected::CreateLambda([OnPicked](const FString& Path)
				{
					OnPicked(Path);
					FSlateApplication::Get().DismissAllMenus();
				});
				FContentBrowserModule& ContentBrowser = FModuleManager::LoadModuleChecked<FContentBrowserModule>(TEXT("ContentBrowser"));
				return StaticCastSharedRef<SWidget>(SNew(SBox).WidthOverride(320.f).HeightOverride(420.f)
					[
						ContentBrowser.Get().CreatePathPicker(Config)
					]);
			});
	}

	/** One labelled number, as in "444 assets". */
	TSharedRef<SWidget> MakeStat(TAttribute<FText> Value, const FString& Label)
	{
		return SNew(SBox).Padding(FMargin(0.f, 0.f, 24.f, 0.f))
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(STextBlock).Font(FCoreStyle::GetDefaultFontStyle("Bold", 14)).Text(Value)
				]
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground()).Text(AsText(Label))
				]
			];
	}

	TSharedRef<SWidget> MakeCheckBox(bool& bValue, const FString& Label, const FString& Hint, TAttribute<bool> IsEnabled = true,
		TAttribute<EVisibility> Visibility = EVisibility::Visible, TFunction<void()> OnChanged = nullptr)
	{
		bool* Value = &bValue;
		return SNew(SBox).Padding(FMargin(0.f, 4.f)).Visibility(Visibility)
			[
				SNew(SCheckBox)
				.IsEnabled(IsEnabled)
				.IsChecked_Lambda([Value]() { return *Value ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
				.OnCheckStateChanged_Lambda([Value, OnChanged](ECheckBoxState State)
				{
					*Value = State == ECheckBoxState::Checked;
					if (OnChanged)
					{
						OnChanged();
					}
				})
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot().AutoHeight()[ SNew(STextBlock).Text(AsText(Label)) ]
					+ SVerticalBox::Slot().AutoHeight()[ MakeHint(AsText(Hint)) ]
				]
			];
	}
}

// Move ---------------------------------------------------------------------------------------------------------------

class SAssetMoverMovePanel : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SAssetMoverMovePanel) {}
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);
	void SetSource(const FString& Path, const FString& InDestination = FString());

private:
	enum class EAction : uint8
	{
		None,
		UseReplace,
		UseOtherName,
		DifferentProject,
	};

	struct FCheck
	{
		AssetMover::Text::ESeverity Severity = AssetMover::Text::ESeverity::Info;
		bool bOk = false;
		FString Title;
		FString Detail;
		EAction Action = EAction::None;
	};

	void RefreshSource();
	void RefreshEnvironment();
	void RefreshChecks();
	void RebuildChecks();
	void RebuildNewPacks();
	void StartMove();
	FString GetSuggestedName() const;
	/** Compares the destination with its recorded baseline and, when asked, the retained packages with the incoming ones. Reads only. */
	void RunReview();
	void RebuildReview();
	FString GetReviewKey() const { return FString::Printf(TEXT("%s|%s|%d"), *SourcePath, *Destination, bDeepCompare ? 1 : 0); }

	FString SourcePath;
	FString Destination;
	bool bDestinationEdited = false;
	bool bBackup = true;
	bool bReopen = true;
	bool bReplace = false;
	bool bShowWindow = true;
	bool bOtherEditorIsDifferentProject = false;

	// Review update: what the last review of this source and destination found.
	bool bDeepCompare = false;
	FString ReviewKey;
	FAssetMoverPreview ReviewPreview;
	TArray<FString> ReviewLines;
	TSharedPtr<SVerticalBox> ReviewBox;

	// From the asset registry and the disk, when the source changes.
	int32 PackageCount = 0;
	int32 MapCount = 0;
	int32 VfxCount = 0;
	int32 WorldPartitionMaps = 0;
	int32 ActorFiles = 0;
	int64 Bytes = 0;

	// From the machine, on "Check again".
	bool bOtherEditorRunning = false;
	bool bJobRunning = false;

	bool bDestinationExists = false;
	TArray<FCheck> Checks;
	bool bCanMove = false;

	TSharedPtr<SEditableTextBox> SourceBox;
	TSharedPtr<SEditableTextBox> DestinationBox;
	TSharedPtr<SVerticalBox> ChecksBox;
	TSharedPtr<SWrapBox> NewPacksBox;
};

void SAssetMoverMovePanel::Construct(const FArguments& InArgs)
{
	const UAssetMoverSettings* Settings = GetDefault<UAssetMoverSettings>();
	bBackup = Settings->bBackupBeforeMove;
	bShowWindow = GetDefault<UAssetMoverUserSettings>()->bShowProgressWindow;

	const FMargin Section(0.f, 0.f, 0.f, 18.f);
	ChildSlot
	[
		SNew(SScrollBox)
		+ SScrollBox::Slot().Padding(20.f, 16.f)
		[
			SNew(SVerticalBox)

			// What to move
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)[ MakeSectionTitle(TEXT("What to move")) ]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f).Padding(0.f, 0.f, 6.f, 0.f)
				[
					SAssignNew(SourceBox, SEditableTextBox)
					.HintText(LOCTEXT("SourceHint", "A content folder, such as /Game/Castle"))
					.OnTextCommitted_Lambda([this](const FText& Text, ETextCommit::Type) { SetSource(Text.ToString()); })
				]
				+ SHorizontalBox::Slot().AutoWidth()
				[
					MakeFolderBrowser([this]() { return SourcePath.IsEmpty() ? FString(TEXT("/Game")) : SourcePath; },
						[this](const FString& Path) { SetSource(Path); })
				]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 10.f)
			[
				SAssignNew(NewPacksBox, SWrapBox).UseAllottedSize(true).InnerSlotPadding(FVector2D(8.f, 4.f))
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(Section)
			[
				SNew(SHorizontalBox)
				.Visibility_Lambda([this]() { return SourcePath.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
				+ SHorizontalBox::Slot().AutoWidth()[ MakeStat(TAttribute<FText>::CreateLambda([this]() { return FText::AsNumber(PackageCount); }), TEXT("assets")) ]
				+ SHorizontalBox::Slot().AutoWidth()[ MakeStat(TAttribute<FText>::CreateLambda([this]() { return FText::AsNumber(MapCount); }), TEXT("maps")) ]
				+ SHorizontalBox::Slot().AutoWidth()[ MakeStat(TAttribute<FText>::CreateLambda([this]() { return FText::AsNumber(ActorFiles); }), TEXT("actor files")) ]
				+ SHorizontalBox::Slot().AutoWidth()[ MakeStat(TAttribute<FText>::CreateLambda([this]() { return AsText(AssetMover::Text::FormatBytes(Bytes)); }), TEXT("on disk")) ]
			]

			// Move to
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)[ MakeSectionTitle(TEXT("Move to")) ]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 4.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f).Padding(0.f, 0.f, 6.f, 0.f)
				[
					SAssignNew(DestinationBox, SEditableTextBox)
					.HintText(LOCTEXT("DestinationHint", "Where the folder goes, such as /Game/ThirdParty/Castle"))
					.OnTextChanged_Lambda([this](const FText& Text)
					{
						Destination = AssetMover::NormalizeContentPath(Text.ToString());
						bDestinationEdited = true;
						RefreshChecks();
					})
				]
				+ SHorizontalBox::Slot().AutoWidth()
				[
					MakeFolderBrowser([this]() { return FPaths::GetPath(Destination).IsEmpty() ? FString(TEXT("/Game")) : FPaths::GetPath(Destination); },
						[this](const FString& Path)
						{
							// Picking a folder means "put it in here".
							const FString Name = FPaths::GetCleanFilename(SourcePath);
							DestinationBox->SetText(AsText(Name.IsEmpty() ? Path : AssetMover::NormalizeContentPath(Path / Name)));
						})
				]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(Section)
			[
				MakeHint(FText::Format(LOCTEXT("DestinationDefault", "Default: the Destination Root ({0}) plus the folder name. Change it in Project Settings > Plugins > Asset Mover."),
					AsText(GetDefault<UAssetMoverSettings>()->GetDestinationRoot())))
			]

			// Options
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 4.f)[ MakeSectionTitle(TEXT("Options")) ]
			+ SVerticalBox::Slot().AutoHeight()
			[
				MakeCheckBox(bReplace, TEXT("Replace the existing folder"),
					TEXT("Use this when the pack is a newer version of one you moved before. The old copy is backed up, then replaced."),
					true, TAttribute<EVisibility>::CreateLambda([this]() { return bDestinationExists ? EVisibility::Visible : EVisibility::Collapsed; }),
					[this]() { if (bReplace) { bBackup = true; } RefreshChecks(); })
			]
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(SBox)
				[
					MakeCheckBox(bBackup, TEXT("Back up first"),
						FString::Printf(TEXT("Copies the pack to %s so it can be restored from History."), *GetShownBackupDirectory()),
						TAttribute<bool>::CreateLambda([this]() { return !bReplace; }), EVisibility::Visible, [this]() { RefreshChecks(); })
				]
			]
			+ SVerticalBox::Slot().AutoHeight()
			[
				MakeCheckBox(bReopen, TEXT("Reopen the editor when done"), TEXT("The editor opens again on this project and shows the result."))
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(Section)
			[
				MakeCheckBox(bShowWindow, TEXT("Show the progress window"),
					TEXT("A window shows each step while the editor is closed. Off: a console window shows the log instead. The default is in Editor Preferences > Plugins > Asset Mover."))
			]

			// Review update (only when replacing)
			+ SVerticalBox::Slot().AutoHeight().Padding(Section)
			[
				SNew(SVerticalBox)
				.Visibility_Lambda([this]() { return bReplace && bDestinationExists ? EVisibility::Visible : EVisibility::Collapsed; })
				+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 4.f)[ MakeSectionTitle(TEXT("Review update")) ]
				+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 4.f)
				[
					MakeHint(LOCTEXT("ReviewHint", "Compares this pack with the copy it replaces, and lists files someone changed there by hand since the last move. It only reads; nothing is merged, redirected or changed."))
				]
				+ SVerticalBox::Slot().AutoHeight()
				[
					MakeCheckBox(bDeepCompare, TEXT("Also compare exported objects and project references"),
						TEXT("Reads package headers to find objects the new version removes, renames or reclassifies, and project assets that still use them. Can take a minute on a big pack."),
						true, EVisibility::Visible, [this]() { ReviewLines.Reset(); ReviewKey.Reset(); RebuildReview(); RefreshChecks(); })
				]
				+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 4.f, 0.f, 6.f).HAlign(HAlign_Left)
				[
					MakeButton(TEXT("Review update"), [this]() { RunReview(); }, false, TAttribute<bool>::CreateLambda([this]() { return !SourcePath.IsEmpty() && bReplace && bDestinationExists; }))
				]
				+ SVerticalBox::Slot().AutoHeight()
				[
					SAssignNew(ReviewBox, SVerticalBox)
				]
			]

			// Checks
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)[ MakeSectionTitle(TEXT("Checks")) ]
				+ SHorizontalBox::Slot().AutoWidth()
				[
					MakeButton(TEXT("Check again"), [this]() { RebuildNewPacks(); RefreshSource(); RefreshEnvironment(); RefreshChecks(); })
				]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(Section)
			[
				SNew(SBorder)
				.BorderImage(AssetMover::Widgets::GetRecessedBrush())
				.Padding(12.f)
				[
					SAssignNew(ChecksBox, SVerticalBox)
				]
			]

			// What happens next
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)[ MakeSectionTitle(TEXT("What happens next")) ]
			+ SVerticalBox::Slot().AutoHeight().Padding(Section)
			[
				MakeHint(TAttribute<FText>::CreateLambda([this]()
				{
					return AsText(FString::Printf(TEXT("1. The editor saves your work and closes.\n2. %s Large packs can take 20 minutes or more.\n3. %s\n\nNothing is deleted. If something goes wrong you can resume the move, or restore the backup, from History."),
						bShowWindow ? TEXT("A progress window shows each step.") : TEXT("A console window shows the log."),
						bReopen ? TEXT("The editor reopens and shows what changed, with anything that needs your attention.") : TEXT("Open the editor again when it's done; History shows what changed.")));
				}))
			]

			+ SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Right)
			[
				MakeButton(TEXT("Close editor and move"), [this]() { StartMove(); }, true, TAttribute<bool>::CreateLambda([this]() { return bCanMove; }))
			]
		]
	];

	RebuildNewPacks();
	RefreshEnvironment();
	RefreshChecks();
}

void SAssetMoverMovePanel::RebuildNewPacks()
{
	NewPacksBox->ClearChildren();
	const TArray<FString> Folders = FAssetMoverEditor::GetNewPackFolders();
	if (Folders.IsEmpty())
	{
		return;
	}
	NewPacksBox->AddSlot()[ MakeHint(LOCTEXT("NewPacks", "New packs found in /Game:")) ];
	for (const FString& Folder : Folders)
	{
		NewPacksBox->AddSlot()
		[
			SNew(SHyperlink)
			.Text(AsText(Folder))
			.OnNavigate_Lambda([this, Folder]() { SetSource(Folder); })
		];
	}
}

void SAssetMoverMovePanel::SetSource(const FString& Path, const FString& InDestination)
{
	SourcePath = AssetMover::NormalizeContentPath(Path);
	if (SourcePath == TEXT("/"))
	{
		SourcePath.Reset();
	}
	SourceBox->SetText(AsText(SourcePath));
	bReplace = false;
	if (!InDestination.IsEmpty())
	{
		Destination = AssetMover::NormalizeContentPath(InDestination);
		bDestinationEdited = true;
	}
	else if (!bDestinationEdited || Destination.IsEmpty())
	{
		Destination = SourcePath.IsEmpty() ? FString() : GetDefault<UAssetMoverSettings>()->GetDestinationRoot() / FPaths::GetCleanFilename(SourcePath);
	}
	DestinationBox->SetText(AsText(Destination));
	// SetText reports a change, which marks the destination as typed in; a destination that follows the source is not.
	bDestinationEdited = !InDestination.IsEmpty();
	RefreshSource();
	RefreshChecks();
}

void SAssetMoverMovePanel::RefreshSource()
{
	PackageCount = MapCount = VfxCount = WorldPartitionMaps = ActorFiles = 0;
	Bytes = 0;
	if (SourcePath.IsEmpty())
	{
		return;
	}

	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	TArray<FAssetData> Assets;
	AssetRegistry.GetAssetsByPath(FName(*SourcePath), Assets, true, true);
	TSet<FName> Packages;
	TArray<FString> Maps;
	for (const FAssetData& Asset : Assets)
	{
		Packages.Add(Asset.PackageName);
		if (Asset.AssetClassPath == UWorld::StaticClass()->GetClassPathName())
		{
			Maps.AddUnique(Asset.PackageName.ToString());
		}
		VfxCount += AssetMover::IsVfxClass(Asset.AssetClassPath.GetAssetName().ToString()) ? 1 : 0;
	}
	PackageCount = Packages.Num();
	MapCount = Maps.Num();
	for (const FString& Map : Maps)
	{
		WorldPartitionMaps += AssetMover::GetExternalDirectoriesForMap(Map).IsEmpty() ? 0 : 1;
	}

	FString Directory;
	for (const FString& ContentPath : { SourcePath, AssetMover::GetExternalActorsPath(SourcePath), AssetMover::GetExternalObjectsPath(SourcePath) })
	{
		if (AssetMover::ContentPathToDirectory(ContentPath, Directory))
		{
			const AssetMover::FDirStats Stats = AssetMover::GetDirStats(Directory);
			Bytes += Stats.Bytes;
			if (ContentPath != SourcePath)
			{
				ActorFiles += Stats.Files;
			}
		}
	}
}

void SAssetMoverMovePanel::RefreshEnvironment()
{
	bOtherEditorRunning = AssetMover::IsAnyEditorRunning();
	bJobRunning = false;
	for (const FString& JobId : AssetMover::ListJobIds())
	{
		bJobRunning |= AssetMover::IsJobRunning(JobId);
	}
	if (!bJobRunning)
	{
		// Also catch non-job lock holders such as -ScanOrphans or a batch between jobs.
		FSystemWideCriticalSection LockProbe(AssetMover::GetProjectLockName(), FTimespan::Zero());
		bJobRunning = !LockProbe.IsValid();
	}
}

FString SAssetMoverMovePanel::GetSuggestedName() const
{
	FString Directory;
	for (int32 Suffix = 2; Suffix < 100; ++Suffix)
	{
		const FString Candidate = FString::Printf(TEXT("%s_%d"), *Destination, Suffix);
		if (!AssetMover::ContentPathToDirectory(Candidate, Directory) || !IFileManager::Get().DirectoryExists(*Directory))
		{
			return Candidate;
		}
	}
	return Destination + TEXT("_New");
}

void SAssetMoverMovePanel::RunReview()
{
	if (SourcePath.IsEmpty() || !bReplace || !bDestinationExists)
	{
		return;
	}
	FScopedSlowTask Slow(0.f, LOCTEXT("Reviewing", "Comparing the pack with the one it replaces..."));
	Slow.MakeDialog();
	ReviewPreview = FAssetMoverPreview();
	FString Error;
	bool bOk = AssetMover::BuildLocalChanges(Destination, ReviewPreview, Error);
	if (bOk && bDeepCompare)
	{
		bOk = AssetMover::BuildDeepCompare(SourcePath, Destination, ReviewPreview, Error);
	}
	ReviewKey = GetReviewKey();
	ReviewLines = bOk ? AssetMover::DescribeUpdateReview(ReviewPreview) : TArray<FString>{ FString::Printf(TEXT("The review could not finish: %s"), *Error) };
	if (bOk && ReviewLines.IsEmpty())
	{
		ReviewLines.Add(TEXT("Nothing to report."));
	}
	RebuildReview();
	RefreshChecks();
}

void SAssetMoverMovePanel::RebuildReview()
{
	ReviewBox->ClearChildren();
	if (ReviewKey != GetReviewKey() || ReviewLines.IsEmpty())
	{
		return;
	}
	TSharedRef<SVerticalBox> Lines = SNew(SVerticalBox);
	for (const FString& Line : ReviewLines)
	{
		Lines->AddSlot().AutoHeight().Padding(0.f, 2.f)[ SNew(STextBlock).AutoWrapText(true).Text(AsText(Line)) ];
	}
	ReviewBox->AddSlot().AutoHeight()
	[
		SNew(SBorder).BorderImage(AssetMover::Widgets::GetRecessedBrush()).Padding(12.f)[ Lines ]
	];
}

void SAssetMoverMovePanel::RefreshChecks()
{
	using AssetMover::Text::ESeverity;
	Checks.Reset();
	auto Add = [this](ESeverity Severity, bool bOk, const FString& Title, const FString& Detail = FString(), EAction Action = EAction::None)
	{
		FCheck& Check = Checks.AddDefaulted_GetRef();
		Check.Severity = Severity;
		Check.bOk = bOk;
		Check.Title = Title;
		Check.Detail = Detail;
		Check.Action = Action;
	};

	bDestinationExists = false;
	if (SourcePath.IsEmpty())
	{
		Add(ESeverity::Info, false, TEXT("Choose a folder to move"), TEXT("Pick it with Browse, type its content path, or right-click it in the Content Browser and choose Move Safely."));
		RebuildChecks();
		return;
	}

	FString Error;
	if (!AssetMover::ValidateMove(SourcePath, Destination, Error))
	{
		Add(ESeverity::Error, false, Error);
	}
	else if (PackageCount == 0)
	{
		Add(ESeverity::Error, false, FString::Printf(TEXT("%s has no assets to move"), *SourcePath));
	}
	else
	{
		Add(ESeverity::Info, true, FString::Printf(TEXT("%s is part of this project"), *SourcePath));

		FString SourceDir, DestinationDir, DestinationActorsDir, DestinationObjectsDir;
		AssetMover::ContentPathToDirectory(SourcePath, SourceDir);
		AssetMover::ContentPathToDirectory(Destination, DestinationDir);
		AssetMover::ContentPathToDirectory(AssetMover::GetExternalActorsPath(Destination), DestinationActorsDir);
		AssetMover::ContentPathToDirectory(AssetMover::GetExternalObjectsPath(Destination), DestinationObjectsDir);
		IFileManager& FileManager = IFileManager::Get();
		bDestinationExists = AssetMover::DoesDestinationExist(DestinationDir, DestinationActorsDir, DestinationObjectsDir);
		if (!bDestinationExists)
		{
			bReplace = false;
			Add(ESeverity::Info, true, FString::Printf(TEXT("%s is free"), *Destination));
		}
		else if (bReplace)
		{
			Add(ESeverity::Warning, true, FString::Printf(TEXT("%s will be replaced"), *Destination),
				TEXT("The copy there now is backed up first, then replaced by this folder."));
		}
		else
		{
			Add(ESeverity::Error, false, FString::Printf(TEXT("%s already exists"), *Destination),
				TEXT("If this is a newer version of the same pack, replace the old one. Otherwise choose another name."), EAction::UseReplace);
		}

		// A map named like the folder shares the folder's actor folder; see the Preflight step.
		for (const FString& ContentPath : { SourcePath, Destination })
		{
			FString FolderDir, ActorsDir, ObjectsDir;
			AssetMover::ContentPathToDirectory(ContentPath, FolderDir);
			AssetMover::ContentPathToDirectory(AssetMover::GetExternalActorsPath(ContentPath), ActorsDir);
			AssetMover::ContentPathToDirectory(AssetMover::GetExternalObjectsPath(ContentPath), ObjectsDir);
			if (FPaths::FileExists(FolderDir + FPackageName::GetMapPackageExtension())
				&& (AssetMover::DirectoryHasFiles(ActorsDir) || AssetMover::DirectoryHasFiles(ObjectsDir)))
			{
				Add(ESeverity::Error, false, FString::Printf(TEXT("A map has the same name as the folder: %s.umap"), *ContentPath),
					TEXT("It sits beside the folder and shares its actor files, so moving the folder would split that map from its actors. Move or rename the map first."));
			}
		}

		// Names the other platform's file system would refuse (reserved names, trailing periods...), before any file is read.
		{
			AssetMover::Portability::FResult NameResult;
			FString Mount, Relative;
			AssetMover::SplitMount(Destination, Mount, Relative);
			AssetMover::Portability::CheckPathSegments(Relative, AssetMover::Portability::ResolveRules(GetDefault<UAssetMoverSettings>()->Portability), NameResult);
			if (NameResult.HasBlocking())
			{
				Add(ESeverity::Error, false, TEXT("The destination name will not work on every platform you check"), FString::Join(NameResult.Describe(true), TEXT("\n")));
			}
		}
		if (bReplace && ReviewKey == GetReviewKey() && !ReviewPreview.LocalChangesState.IsEmpty())
		{
			const bool bBlock = GetDefault<UAssetMoverSettings>()->LocalChanges == EAssetMoverLocalChangesPolicy::Block;
			if (ReviewPreview.LocalChangesState == TEXT("changes"))
			{
				Add(bBlock ? ESeverity::Error : ESeverity::Warning, !bBlock, FString::Printf(TEXT("%d files at %s changed since the last move"),
						ReviewPreview.LocallyModified.Num() + ReviewPreview.LocallyAdded.Num() + ReviewPreview.LocallyDeleted.Num(), *Destination),
					bBlock ? TEXT("Local Changes is set to Block in Project Settings > Plugins > Asset Mover. Replace overwrites them; they stay in the backup.") : TEXT("Replace overwrites them. They stay in the backup, and packages are never merged."));
			}
			else if (ReviewPreview.LocalChangesState == TEXT("unknown"))
			{
				Add(ESeverity::Warning, true, TEXT("Local changes at the destination could not be checked"), ReviewPreview.LocalChangesNote);
			}
		}

		const bool bNeedsBackup = bBackup || bReplace;
		if (bNeedsBackup)
		{
			int64 Needed = Bytes;
			if (bReplace)
			{
				Needed += AssetMover::GetDirStats(DestinationDir).Bytes + AssetMover::GetDirStats(DestinationActorsDir).Bytes + AssetMover::GetDirStats(DestinationObjectsDir).Bytes;
			}
			const FString BackupDir = GetDefault<UAssetMoverSettings>()->GetBackupDirectory();
			FString ExistingParent = BackupDir;
			while (!ExistingParent.IsEmpty() && !FileManager.DirectoryExists(*ExistingParent))
			{
				const FString Parent = FPaths::GetPath(ExistingParent);
				if (Parent == ExistingParent)
				{
					break;
				}
				ExistingParent = Parent;
			}
			uint64 Total = 0, Free = 0;
			if (FPlatformMisc::GetDiskTotalAndFreeSpace(ExistingParent, Total, Free))
			{
				const uint64 Reserve = static_cast<uint64>(GetDefault<UAssetMoverSettings>()->MinimumFreeSpaceGB) * 1024ull * 1024ull * 1024ull;
				const bool bEnough = Free >= static_cast<uint64>(Needed * 1.1) + Reserve;
				Add(bEnough ? ESeverity::Info : ESeverity::Error, bEnough,
					bEnough ? TEXT("Enough disk space for the backup") : TEXT("Not enough disk space for the backup"),
					FString::Printf(TEXT("Needs %s plus a %s reserve, %s free.%s"), *AssetMover::Text::FormatBytes(Needed), *AssetMover::Text::FormatBytes(static_cast<int64>(Reserve)), *AssetMover::Text::FormatBytes(static_cast<int64>(Free)),
						bEnough ? TEXT("") : TEXT(" Free up space, or choose another backup folder in Project Settings > Plugins > Asset Mover.")));
			}
		}
		else
		{
			Add(ESeverity::Warning, true, TEXT("No backup"), TEXT("Without a backup, the move can't be undone from History."));
		}

		const TArray<AssetMover::FRedirectPair> MoveRedirects = AssetMover::GetRedirectsForMove(SourcePath, Destination);
		int32 RedirectsToAdd = 0;
		FString RedirectError;
		if (!AssetMover::AddRedirectsToIniFile(AssetMover::GetDefaultEngineIniPath(), MoveRedirects, false, FString(), RedirectsToAdd, RedirectError)
			|| !AssetMover::CheckLiveRedirectsConflict(MoveRedirects, RedirectError)
			|| !AssetMover::CheckEngineConfigLayersForRedirectClears(MoveRedirects, RedirectError))
		{
			Add(ESeverity::Error, false, TEXT("The old path can't be redirected"), RedirectError);
		}
		else if (RedirectsToAdd > 0 && !AssetMover::CanWriteFile(AssetMover::GetDefaultEngineIniPath(), RedirectError))
		{
			Add(ESeverity::Error, false, TEXT("Config/DefaultEngine.ini can't be written"), RedirectError);
		}
		else
		{
			Add(ESeverity::Info, true, TEXT("Old references will keep working"),
				FString::Printf(TEXT("A permanent redirect in Config/DefaultEngine.ini sends %s to the new folder."), *SourcePath));
		}

		const FString InterruptedRollback = AssetMover::FindInterruptedRollbackOverlap(SourcePath, Destination, FString());
		if (!InterruptedRollback.IsEmpty())
		{
			Add(ESeverity::Error, false, TEXT("A rollback did not finish"),
				FString::Printf(TEXT("The rollback of job %s touches these folders and stopped part way. Run its rollback again from History first; if its report is missing or damaged, repair or delete %s. If it moved a plugin's content, enable that plugin first."), *InterruptedRollback, *AssetMover::GetJobDirectory(InterruptedRollback)));
		}

		if (WorldPartitionMaps > 0)
		{
			Add(ESeverity::Info, true, FString::Printf(TEXT("%d %s World Partition"), WorldPartitionMaps, WorldPartitionMaps == 1 ? TEXT("map uses") : TEXT("maps use")),
				FString::Printf(TEXT("Their %d actor files move with them and are updated for the new path."), ActorFiles));
		}
	}

	if (const IConsoleVariable* Relocation = IConsoleManager::Get().FindConsoleVariable(TEXT("Package.Relocation")))
	{
		if (Relocation->GetInt() != 0)
		{
			Add(ESeverity::Error, false, TEXT("Package.Relocation is on"), TEXT("It rewrites unrelated references relative to the move. Set it to 0 first."));
		}
	}
	if (bJobRunning)
	{
		Add(ESeverity::Error, false, TEXT("Another move is still running"), TEXT("Wait for it to finish; History shows it."));
	}
	if (bOtherEditorRunning)
	{
		FString ActiveChildInfo;
		if (AssetMover::HasAnyRunningJobChild(&ActiveChildInfo))
		{
			bOtherEditorIsDifferentProject = false;
			Add(ESeverity::Error, false, TEXT("An Asset Mover worker is still running for this project"),
				FString::Printf(TEXT("Wait for the worker (%s) to finish or end it before starting another move."), *ActiveChildInfo));
		}
#if PLATFORM_LINUX
		else
		{
			bOtherEditorIsDifferentProject = false;
			Add(ESeverity::Error, false, TEXT("Another Unreal Editor or commandlet is open on this project"),
				TEXT("Close it first: another process using this project would overwrite the moved files."));
		}
#else
		else if (AssetMover::IsAnyCommandletProcessRunning())
		{
			bOtherEditorIsDifferentProject = false;
			Add(ESeverity::Error, false, TEXT("An Unreal commandlet (UnrealEditor-Cmd.exe) is running on this project"),
				TEXT("Wait for it to finish before starting a move so no commandlet writes over the moved files. A commandlet whose command line cannot be read (for example one running as administrator) counts too."));
		}
		else
		{
			Add(bOtherEditorIsDifferentProject ? ESeverity::Warning : ESeverity::Error, bOtherEditorIsDifferentProject, TEXT("Another Unreal Editor is open"),
				TEXT("Close it first: an editor open on this project would overwrite the moved files. If it is a different project, you can carry on."),
				EAction::DifferentProject);
		}
#endif
	}
	else
	{
		Add(ESeverity::Info, true, TEXT("No other Unreal Editor is open"), TEXT("This editor closes itself when you start."));
	}

	RebuildChecks();
}

void SAssetMoverMovePanel::RebuildChecks()
{
	using AssetMover::Text::ESeverity;
	if (ReviewBox.IsValid())
	{
		RebuildReview();
	}
	bCanMove = !SourcePath.IsEmpty() && !Checks.ContainsByPredicate([](const FCheck& Check) { return !Check.bOk; });
	// Problems first, then warnings, then what is fine.
	Checks.StableSort([](const FCheck& A, const FCheck& B)
	{
		auto Rank = [](const FCheck& Check) { return !Check.bOk ? 0 : Check.Severity == ESeverity::Warning ? 1 : 2; };
		return Rank(A) < Rank(B);
	});

	ChecksBox->ClearChildren();
	for (const FCheck& Check : Checks)
	{
		const FSlateBrush* Icon = !Check.bOk
			? FAppStyle::GetBrush(Check.Severity == ESeverity::Info ? "Icons.InfoWithColor" : "Icons.ErrorWithColor")
			: Check.Severity == ESeverity::Warning ? FAppStyle::GetBrush("Icons.WarningWithColor") : FAppStyle::GetBrush("Icons.SuccessWithColor");

		TSharedRef<SVerticalBox> Content = SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight()[ SNew(STextBlock).AutoWrapText(true).Text(AsText(Check.Title)) ];
		if (!Check.Detail.IsEmpty())
		{
			Content->AddSlot().AutoHeight().Padding(0.f, 1.f, 0.f, 0.f)[ MakeHint(AsText(Check.Detail)) ];
		}
		if (Check.Action == EAction::UseReplace)
		{
			const FString Suggested = GetSuggestedName();
			Content->AddSlot().AutoHeight().Padding(0.f, 6.f, 0.f, 0.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().AutoWidth().Padding(0.f, 0.f, 6.f, 0.f)
				[
					MakeButton(TEXT("Replace existing"), [this]() { bReplace = true; bBackup = true; RefreshChecks(); })
				]
				+ SHorizontalBox::Slot().AutoWidth()
				[
					MakeButton(FString::Printf(TEXT("Use %s"), *Suggested), [this, Suggested]() { DestinationBox->SetText(AsText(Suggested)); })
				]
			];
		}
		else if (Check.Action == EAction::DifferentProject)
		{
			Content->AddSlot().AutoHeight().Padding(0.f, 4.f, 0.f, 0.f)
			[
				SNew(SCheckBox)
				.IsChecked_Lambda([this]() { return bOtherEditorIsDifferentProject ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
				.OnCheckStateChanged_Lambda([this](ECheckBoxState State)
				{
					bOtherEditorIsDifferentProject = State == ECheckBoxState::Checked;
					RefreshChecks();
				})
				[
					SNew(STextBlock).Text(LOCTEXT("DifferentProject", "It's a different project. Carry on."))
				]
			];
		}

		ChecksBox->AddSlot().AutoHeight().Padding(0.f, 4.f)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Top).Padding(0.f, 1.f, 10.f, 0.f)[ SNew(SImage).Image(Icon) ]
			+ SHorizontalBox::Slot().FillWidth(1.f)[ Content ]
		];
	}

	ChecksBox->AddSlot().AutoHeight().Padding(0.f, 8.f, 0.f, 0.f)
	[
		SNew(STextBlock)
		.Font(FCoreStyle::GetDefaultFontStyle("Bold", 10))
		.ColorAndOpacity(bCanMove ? FStyleColors::Success : FSlateColor::UseSubduedForeground())
		.Text(bCanMove ? LOCTEXT("Ready", "Ready to move.") : LOCTEXT("NotReady", "Fix the problems above to move."))
		.Visibility(SourcePath.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible)
	];
}

void SAssetMoverMovePanel::StartMove()
{
	RefreshEnvironment();
	RefreshChecks();
	if (!bCanMove)
	{
		return;
	}

	FAssetMoverJob Job;
	Job.JobId = AssetMover::MakeJobId();
	Job.Source = SourcePath;
	Job.Destination = Destination;
	Job.bReplaceExisting = bReplace;
	Job.bBackup = bBackup || bReplace;
	Job.bRelaunchEditor = bReopen;
	Job.RequestedBy = TEXT("editor");
	Job.CreatedUtc = AssetMover::UtcNow();

	FText Error;
	if (!FAssetMoverEditor::LaunchJob(Job, bShowWindow, bOtherEditorRunning && bOtherEditorIsDifferentProject, Error))
	{
		FMessageDialog::Open(EAppMsgType::Ok, Error, LOCTEXT("LaunchFailedTitle", "Asset Mover"));
	}
}

// History ------------------------------------------------------------------------------------------------------------

class SAssetMoverHistoryPanel : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SAssetMoverHistoryPanel) {}
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs, SAssetMoverWindow* InOwner);
	void Refresh();
	void Select(const FString& JobId);

private:
	struct FJobRow
	{
		FString JobId;
		FAssetMoverJob Job;
		FAssetMoverReport Report;
		bool bHasReport = false;
		bool bRunning = false;
		bool bInterrupted = false;
	};

	void RebuildList();
	void RebuildDetails();
	/** Shows what Restore from backup would do, without changing anything (see -PreviewRollback). */
	void PreviewRestore(const FString& JobId);
	const FJobRow* GetSelected() const;
	FString GetShownStatus(const FJobRow& Row) const;

	SAssetMoverWindow* Owner = nullptr;
	TArray<FJobRow> Rows;
	FString SelectedJobId;
	/** Failed actor files ticked for "Retry selected findings", by owning map. */
	TMap<FString, TSet<FString>> SelectedActors;
	TSharedPtr<SVerticalBox> ListBox;
	TSharedPtr<SBox> DetailsBox;
};

void SAssetMoverHistoryPanel::Construct(const FArguments& InArgs, SAssetMoverWindow* InOwner)
{
	Owner = InOwner;
	ChildSlot
	[
		SNew(SSplitter)
		+ SSplitter::Slot().Value(0.36f)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight().Padding(12.f, 12.f, 12.f, 6.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)[ MakeSectionTitle(TEXT("Moves")) ]
				+ SHorizontalBox::Slot().AutoWidth()[ MakeButton(TEXT("Refresh"), [this]() { Refresh(); }) ]
			]
			+ SVerticalBox::Slot().FillHeight(1.f)
			[
				SNew(SScrollBox)
				+ SScrollBox::Slot().Padding(6.f, 0.f)[ SAssignNew(ListBox, SVerticalBox) ]
			]
		]
		+ SSplitter::Slot().Value(0.64f)
		[
			SNew(SScrollBox)
			+ SScrollBox::Slot().Padding(20.f, 16.f)[ SAssignNew(DetailsBox, SBox) ]
		]
	];
	Refresh();
}

FString SAssetMoverHistoryPanel::GetShownStatus(const FJobRow& Row) const
{
	if (!Row.bHasReport)
	{
		return TEXT("not_started");
	}
	if (Row.bRunning)
	{
		return Row.Report.Status;
	}
	return Row.bInterrupted ? FString(TEXT("interrupted")) : Row.Report.Status;
}

void SAssetMoverHistoryPanel::Refresh()
{
	Rows.Reset();
	for (const FString& JobId : AssetMover::ListJobIds())
	{
		FJobRow Row;
		Row.JobId = JobId;
		const FString JobDir = AssetMover::GetJobDirectory(JobId);
		Row.bHasReport = AssetMover::LoadJson(Row.Report, JobDir / TEXT("report.json"));
		if (Row.bHasReport)
		{
			Row.Job = Row.Report.Job;
		}
		else if (!AssetMover::LoadJson(Row.Job, JobDir / TEXT("job.json")))
		{
			continue;
		}
		Row.bRunning = AssetMover::IsJobRunning(JobId);
		Row.bInterrupted = Row.bHasReport && !Row.bRunning && !AssetMover::Text::IsFinishedStatus(Row.Report.Status);
		Rows.Add(MoveTemp(Row));
	}
	if (!GetSelected() && !Rows.IsEmpty())
	{
		SelectedJobId = Rows[0].JobId;
	}
	RebuildList();
	RebuildDetails();
}

void SAssetMoverHistoryPanel::Select(const FString& JobId)
{
	SelectedJobId = JobId;
	Refresh();
}

const SAssetMoverHistoryPanel::FJobRow* SAssetMoverHistoryPanel::GetSelected() const
{
	return Rows.FindByPredicate([this](const FJobRow& Row) { return Row.JobId == SelectedJobId; });
}

void SAssetMoverHistoryPanel::RebuildList()
{
	ListBox->ClearChildren();
	if (Rows.IsEmpty())
	{
		ListBox->AddSlot().AutoHeight().Padding(6.f)[ MakeHint(LOCTEXT("NoMoves", "No moves yet. Each move you start is listed here with its report.")) ];
		return;
	}
	for (const FJobRow& Row : Rows)
	{
		const FString JobId = Row.JobId;
		const bool bSelected = JobId == SelectedJobId;
		ListBox->AddSlot().AutoHeight().Padding(0.f, 2.f)
		[
			SNew(SButton)
			.ButtonStyle(FAppStyle::Get(), "SimpleButton")
			.ContentPadding(0.f)
			.OnClicked_Lambda([this, JobId]() { SelectedJobId = JobId; RebuildList(); RebuildDetails(); return FReply::Handled(); })
			[
				SNew(SBorder)
				.BorderImage(bSelected ? AssetMover::Widgets::GetPanelBrush() : FAppStyle::GetBrush("NoBorder"))
				.Padding(FMargin(10.f, 8.f))
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot().AutoHeight()
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
						[
							SNew(STextBlock)
							.ColorAndOpacity(FSlateColor::UseSubduedForeground())
							.Text(AsText(FormatWhen(Row.Job.CreatedUtc.IsEmpty() ? Row.Report.StartedUtc : Row.Job.CreatedUtc)))
						]
						+ SHorizontalBox::Slot().AutoWidth()[ AssetMover::Widgets::MakeStatusPill(GetShownStatus(Row), false) ]
					]
					+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 3.f, 0.f, 0.f)
					[
						SNew(STextBlock).Text(AsText(Row.Job.Source))
					]
					+ SVerticalBox::Slot().AutoHeight()
					[
						SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground()).Text(AsText(FString(TEXT("\u2192 ")) + Row.Job.Destination))
					]
				]
			]
		];
	}
}

void SAssetMoverHistoryPanel::RebuildDetails()
{
	using namespace AssetMover;
	const FJobRow* Row = GetSelected();
	if (!Row)
	{
		DetailsBox->SetContent(MakeHint(LOCTEXT("PickMove", "Pick a move on the left to see what happened.")));
		return;
	}

	const FString JobId = Row->JobId;
	const FString JobDir = GetJobDirectory(JobId);
	const FAssetMoverReport& Report = Row->Report;
	const FString Status = GetShownStatus(*Row);

	TSharedRef<SVerticalBox> Box = SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(STextBlock)
			.Font(FCoreStyle::GetDefaultFontStyle("Bold", 14))
			.Text(AsText(FString::Printf(TEXT("%s  \u2192  %s"), *Row->Job.Source, *Row->Job.Destination)))
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 6.f, 0.f, 12.f)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().Padding(0.f, 0.f, 10.f, 0.f)[ Widgets::MakeStatusPill(Status, false) ]
			+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
			[
				MakeHint(AsText([&]()
				{
					FString When = FormatWhen(Row->Job.CreatedUtc.IsEmpty() ? Report.StartedUtc : Row->Job.CreatedUtc);
					const FString Took = Row->bHasReport && Text::IsFinishedStatus(Report.Status) ? FormatDuration(Report.StartedUtc, Report.UpdatedUtc) : FString();
					if (!Took.IsEmpty())
					{
						When += TEXT(" \u00B7 took ") + Took;
					}
					return When + TEXT(" \u00B7 job ") + JobId;
				}()))
			]
		];

	if (!Row->bHasReport)
	{
		Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 12.f)
		[
			MakeHint(LOCTEXT("NeverStarted", "This move never started: the editor wrote the job but the run didn't begin. Nothing was changed."))
		];
		const FString Source = Row->Job.Source;
		const FString Destination = Row->Job.Destination;
		Box->AddSlot().AutoHeight().HAlign(HAlign_Left)
		[
			MakeButton(TEXT("Set it up again"), [this, Source, Destination]() { Owner->ShowMove(Source, Destination); }, true)
		];
		DetailsBox->SetContent(Box);
		return;
	}

	Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)
	[
		SNew(STextBlock)
		.AutoWrapText(true)
		.Font(FCoreStyle::GetDefaultFontStyle("Bold", 11))
		.Text(AsText(Row->bRunning ? FString(TEXT("This move is running now. Its progress window, or its console, shows how far it got.")) : Text::GetHeadline(Report, Row->bInterrupted)))
	];
	FString ProjectState = Row->bRunning ? FString() : Text::GetProjectState(Report, Row->bInterrupted);
	if (ProjectState.IsEmpty() && !Row->bRunning)
	{
		ProjectState = Text::GetResultSummary(Report);
	}
	if (!ProjectState.IsEmpty())
	{
		Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)[ SNew(STextBlock).AutoWrapText(true).Text(AsText(ProjectState)) ];
	}

	// Actions
	TSharedRef<SWrapBox> Actions = SNew(SWrapBox).UseAllottedSize(true).InnerSlotPadding(FVector2D(6.f, 6.f));
	if (!Row->bRunning && Text::CanResume(Report, Row->bInterrupted))
	{
		Actions->AddSlot()
		[
			MakeButton(TEXT("Close editor and resume"), [JobId]()
			{
				FText Error;
				if (!FAssetMoverEditor::LaunchExisting(JobId, false, Error))
				{
					FMessageDialog::Open(EAppMsgType::Ok, Error, LOCTEXT("LaunchFailedTitle", "Asset Mover"));
				}
			}, true)
		];
	}
	FString WhyNoRestore;
	if (!Row->bRunning && Text::CanRestore(Report, &WhyNoRestore))
	{
		const FString Source = Row->Job.Source;
		const FString Destination = Row->Job.Destination;
		Actions->AddSlot()
		[
			MakeButton(TEXT("Restore from backup..."), [JobId, Source, Destination]()
			{
				const FText Message = FText::Format(LOCTEXT("ConfirmRestore",
					"Put {0} back as it was before the move?\n\nThe editor closes. The moved copy at {1} is set aside in this job's rollback folder (nothing is deleted), the backup is copied back to {0}, and the redirects this move added are removed.\n\nAnything you saved since the move that points at {1} will need fixing."),
					AsText(Source), AsText(Destination));
				if (FMessageDialog::Open(EAppMsgType::YesNo, Message, LOCTEXT("RestoreTitle", "Restore from backup")) == EAppReturnType::Yes)
				{
					FText Error;
					if (!FAssetMoverEditor::LaunchExisting(JobId, true, Error))
					{
						FMessageDialog::Open(EAppMsgType::Ok, Error, LOCTEXT("LaunchFailedTitle", "Asset Mover"));
					}
				}
			})
		];
	}
	const bool bFinishedOk = Report.Status == TEXT("succeeded") || Report.Status == TEXT("succeeded_with_warnings");
	if (!Row->bRunning && bFinishedOk
		&& (!Report.PackagesNotResaved.IsEmpty() || !Report.VerifyProblems.IsEmpty() || !Report.ActorFilesNotRehomed.IsEmpty() || !Report.CrashedPackages.IsEmpty()))
	{
		Actions->AddSlot()
		[
			MakeButton(TEXT("Retry failed assets"), [JobId]()
			{
				FText Error;
				if (!FAssetMoverEditor::LaunchExisting(JobId, false, Error, TEXT("-Retry")))
				{
					FMessageDialog::Open(EAppMsgType::Ok, Error, LOCTEXT("LaunchFailedTitle", "Asset Mover"));
				}
			}, false, true, TEXT("Closes the editor and redoes only what failed: packages left as they were, actor files that were not rewritten, and the checks that found problems."))
		];
	}
	if (Row->bHasReport && !Row->bRunning && Report.Status != TEXT("rolled_back"))
	{
		Actions->AddSlot()
		[
			MakeButton(TEXT("Preview restore"), [this, JobId]() { PreviewRestore(JobId); }, false, true,
				TEXT("Shows what Restore from backup would do: backup checks, newer jobs, files that are set aside and put back, redirects, and project assets that would lose a package. Changes nothing."))
		];
	}
	if (FPaths::FileExists(JobDir / TEXT("report.md")))
	{
		Actions->AddSlot()[ MakeButton(TEXT("Open report"), [JobDir]() { FPlatformProcess::LaunchFileInDefaultExternalApplication(*(JobDir / TEXT("report.md"))); }) ];
	}
	Actions->AddSlot()[ MakeButton(TEXT("Open job folder"), [JobDir]() { FPlatformProcess::ExploreFolder(*JobDir); }) ];
	if (!Report.BackupDir.IsEmpty() && IFileManager::Get().DirectoryExists(*Report.BackupDir))
	{
		const FString BackupDir = Report.BackupDir;
		Actions->AddSlot()[ MakeButton(TEXT("Open backup folder"), [BackupDir]() { FPlatformProcess::ExploreFolder(*BackupDir); }) ];
	}
	Box->AddSlot().AutoHeight().Padding(0.f, 8.f, 0.f, 18.f)[ Actions ];

	if (!Row->bRunning)
	{
		TSharedPtr<SAssetMoverFindings> Findings;
		Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)[ MakeSectionTitle(TEXT("What to look at")) ];
		Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 18.f)[ SAssignNew(Findings, SAssetMoverFindings) ];
		Findings->SetFindings(Text::DescribeFindings(Report));
	}

	if (!Row->bRunning && bFinishedOk && !Report.ActorFailures.IsEmpty())
	{
		// Failed actor files by map, each map with its own retry. Only a map's recorded findings can be chosen; the rest are kept as they are.
		Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 4.f)[ MakeSectionTitle(TEXT("Failed actors")) ];
		Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 8.f)
		[
			MakeHint(LOCTEXT("FailedActorsHint", "Retrying closes the editor, then loads and saves just these actor files again, resaves their map if needed, and checks it. Findings you do not select stay on record."))
		];
		TArray<FString> MapOrder;
		for (const FAssetMoverActorFailure& Failure : Report.ActorFailures)
		{
			MapOrder.AddUnique(Failure.OwningMap);
		}
		for (const FString& MapName : MapOrder)
		{
			TArray<const FAssetMoverActorFailure*> Failures;
			for (const FAssetMoverActorFailure& Failure : Report.ActorFailures)
			{
				if (Failure.OwningMap == MapName)
				{
					Failures.Add(&Failure);
				}
			}
			TSharedRef<SVerticalBox> MapBox = SNew(SVerticalBox);
			MapBox->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 4.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
				[
					SNew(STextBlock).Font(FCoreStyle::GetDefaultFontStyle("Bold", 10))
					.Text(AsText(FString::Printf(TEXT("%s (%d)"), *Text::ShortName(MapName), Failures.Num())))
				]
				+ SHorizontalBox::Slot().AutoWidth().Padding(6.f, 0.f)
				[
					MakeButton(TEXT("Retry actors in this map"), [JobId, MapName]()
					{
						FText Error;
						if (!FAssetMoverEditor::LaunchExisting(JobId, false, Error, FString::Printf(TEXT("-RetryActorsFor=%s"), *MapName)))
						{
							FMessageDialog::Open(EAppMsgType::Ok, Error, LOCTEXT("LaunchFailedTitle", "Asset Mover"));
						}
					})
				]
			];
			int32 Shown = 0;
			for (const FAssetMoverActorFailure* Failure : Failures)
			{
				if (Failure->ActorPackage.IsEmpty() || ++Shown > 40)
				{
					continue;
				}
				const FString Package = Failure->ActorPackage;
				const FString Why = Failure->Dependency.IsEmpty() ? Failure->Category : FString::Printf(TEXT("%s: needs %s"), *Failure->Category, *Failure->Dependency);
				MapBox->AddSlot().AutoHeight()
				[
					SNew(SCheckBox)
					.IsChecked_Lambda([this, MapName, Package]() { const TSet<FString>* Set = SelectedActors.Find(MapName); return Set && Set->Contains(Package) ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
					.OnCheckStateChanged_Lambda([this, MapName, Package](ECheckBoxState State)
					{
						if (State == ECheckBoxState::Checked) { SelectedActors.FindOrAdd(MapName).Add(Package); }
						else { SelectedActors.FindOrAdd(MapName).Remove(Package); }
					})
					[
						SNew(STextBlock).Text(AsText(FString::Printf(TEXT("%s  (%s)"), *Package, *Why))).OverflowPolicy(ETextOverflowPolicy::MiddleEllipsis)
					]
				];
			}
			MapBox->AddSlot().AutoHeight().Padding(0.f, 4.f, 0.f, 0.f).HAlign(HAlign_Left)
			[
				MakeButton(TEXT("Retry selected findings"), [this, JobId, JobDir, MapName]()
				{
					const TSet<FString>* Chosen = SelectedActors.Find(MapName);
					if (!Chosen || Chosen->IsEmpty())
					{
						FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("NothingSelected", "Tick the actor files to retry first."), LOCTEXT("LaunchFailedTitle", "Asset Mover"));
						return;
					}
					// Saved by the editor and read by the run, which checks every entry against this job and map before it changes anything.
					const FString RequestPath = JobDir / TEXT("retry-request.txt");
					if (!FFileHelper::SaveStringArrayToFile(Chosen->Array(), *RequestPath))
					{
						FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("RequestWriteFailed", "Could not write {0}."), AsText(RequestPath)), LOCTEXT("LaunchFailedTitle", "Asset Mover"));
						return;
					}
					FText Error;
					if (!FAssetMoverEditor::LaunchExisting(JobId, false, Error, FString::Printf(TEXT("-RetryActorsFor=%s -RetryActorsFile=\"%s\""), *MapName, *RequestPath)))
					{
						FMessageDialog::Open(EAppMsgType::Ok, Error, LOCTEXT("LaunchFailedTitle", "Asset Mover"));
					}
				})
			];
			Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 12.f)
			[
				SNew(SBorder).BorderImage(AssetMover::Widgets::GetRecessedBrush()).Padding(10.f)[ MapBox ]
			];
		}
	}

	if (Text::IsRollback(Report))
	{
		static const TArray<FString> RollbackOnly = { TEXT("Rollback") };
		TSharedPtr<SAssetMoverStageList> RestoreSteps;
		Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)[ MakeSectionTitle(TEXT("Restore")) ];
		Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 18.f)[ SAssignNew(RestoreSteps, SAssetMoverStageList).ShowDetails(true) ];
		RestoreSteps->SetStages(RollbackOnly, Report.Stages, FString());
	}
	TSharedPtr<SAssetMoverStageList> Steps;
	Box->AddSlot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)[ MakeSectionTitle(TEXT("Steps")) ];
	Box->AddSlot().AutoHeight()[ SAssignNew(Steps, SAssetMoverStageList).ShowDetails(true) ];
	Steps->SetStages(Text::GetMoveStageNames(), Report.Stages, FString());

	DetailsBox->SetContent(Box);
}

void SAssetMoverHistoryPanel::PreviewRestore(const FString& JobId)
{
	FScopedSlowTask Slow(0.f, LOCTEXT("PreviewingRestore", "Checking what a restore would do..."));
	Slow.MakeDialog();
	FAssetMoverRunOptions Options;
	Options.MinimumFreeSpaceGB = GetDefault<UAssetMoverSettings>()->MinimumFreeSpaceGB;
	FAssetMoverRollbackPreview Preview;
	if (AssetMover::RunRollbackPreview(JobId, Options, &Preview) != 0)
	{
		FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("PreviewFailed", "The restore preview could not be made. The Output Log has the reason."), LOCTEXT("PreviewTitle", "Preview restore"));
		return;
	}
	using AssetMover::Text::FormatBytes;
	int32 LiveFiles = 0, RestoreFiles = 0;
	int64 LiveBytes = 0, RestoreBytes = 0;
	for (const FAssetMoverRollbackFolder& Folder : Preview.Folders)
	{
		LiveFiles += Folder.LiveFiles;
		LiveBytes += Folder.LiveBytes;
		RestoreFiles += Folder.RestoreFiles;
		RestoreBytes += Folder.RestoreBytes;
	}
	FString Message = Preview.bWouldProceed ? FString(TEXT("A restore would go ahead.")) : FString::Printf(TEXT("A restore would be refused: %s"), *Preview.Blocker);
	Message += FString::Printf(TEXT("\n\nBackup: %s\nNewer jobs on these folders: %d\nSet aside: %d files (%s)\nPut back: %d files (%s)\nRedirects removed: %d, kept: %d\nPackages that will no longer exist: %d, used by %d project assets"),
		*Preview.BackupIntegrity, Preview.NewerOverlappingJobs.Num(), LiveFiles, *FormatBytes(LiveBytes), RestoreFiles, *FormatBytes(RestoreBytes),
		Preview.RedirectsRemoved.Num(), Preview.RedirectsRetained.Num(), Preview.PackagesDisappearing.Num(), Preview.ExternalReferencers.Num());
	for (const FString& Note : Preview.Notes)
	{
		Message += TEXT("\n") + Note;
	}
	Message += TEXT("\n\nNothing was changed. The full preview is in the RollbackPreviews folder of this project's Saved/AssetMover.");
	FMessageDialog::Open(EAppMsgType::Ok, AsText(Message), LOCTEXT("PreviewTitle", "Preview restore"));
}

// Cleanup ------------------------------------------------------------------------------------------------------------

class SAssetMoverCleanupPanel : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SAssetMoverCleanupPanel) {}
	SLATE_END_ARGS()

	void Construct(const FArguments& InArgs);
	void Refresh();

private:
	void Scan();
	void RebuildOrphans();
	void RebuildQuarantines();
	void RebuildBackups();

	TArray<AssetMover::FOrphanGroup> Orphans;
	FDateTime LastScan;
	TSharedPtr<SVerticalBox> OrphansBox;
	TSharedPtr<SVerticalBox> QuarantinesBox;
	TSharedPtr<SVerticalBox> BackupsBox;
};

namespace
{
	TSharedRef<SWidget> MakeTableRow(const FString& Main, const FString& Sub, const FString& Size, TSharedRef<SWidget> Buttons = SNullWidget::NullWidget)
	{
		return SNew(SBox).Padding(FMargin(0.f, 4.f))
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot().AutoHeight()[ SNew(STextBlock).Text(AsText(Main)).OverflowPolicy(ETextOverflowPolicy::MiddleEllipsis) ]
					+ SVerticalBox::Slot().AutoHeight()[ MakeHint(AsText(Sub)) ]
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(12.f, 0.f)
				[
					SNew(STextBlock).Text(AsText(Size))
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)[ Buttons ]
			];
	}
}

void SAssetMoverCleanupPanel::Construct(const FArguments& InArgs)
{
	auto Card = [](const FString& Title, const FString& Hint, TSharedRef<SWidget> Header, TSharedPtr<SVerticalBox>& OutBox)
	{
		return SNew(SBorder)
			.BorderImage(AssetMover::Widgets::GetRecessedBrush())
			.Padding(14.f)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)[ MakeSectionTitle(Title) ]
					+ SHorizontalBox::Slot().AutoWidth()[ Header ]
				]
				+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 4.f, 0.f, 8.f)[ MakeHint(AsText(Hint)) ]
				+ SVerticalBox::Slot().AutoHeight()[ SAssignNew(OutBox, SVerticalBox) ]
			];
	};

	ChildSlot
	[
		SNew(SScrollBox)
		+ SScrollBox::Slot().Padding(20.f, 16.f)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 14.f)
			[
				Card(TEXT("Orphaned actor files"),
					TEXT("Actor files left behind by maps that no longer exist. They do nothing, but they can confuse later moves. Quarantining moves them out of Content; nothing is deleted."),
					MakeButton(TEXT("Scan again"), [this]() { Scan(); RebuildOrphans(); }), OrphansBox)
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 14.f)
			[
				Card(TEXT("Quarantine"),
					TEXT("Folders Asset Mover set aside instead of deleting, in Saved/AssetMover/Quarantine. Put one back if it was needed, or delete it once you're sure."),
					SNullWidget::NullWidget, QuarantinesBox)
			]
			+ SVerticalBox::Slot().AutoHeight()
			[
				Card(TEXT("Backups"),
					TEXT("Copies taken before each move, so it can be restored. Delete them once you're happy with a move."),
					SNullWidget::NullWidget, BackupsBox)
			]
		]
	];
	Refresh();
}

void SAssetMoverCleanupPanel::Refresh()
{
	Scan();
	RebuildOrphans();
	RebuildQuarantines();
	RebuildBackups();
}

void SAssetMoverCleanupPanel::Scan()
{
	Orphans = AssetMover::FindOrphanedExternalFiles(true);
	LastScan = FDateTime::Now();
}

void SAssetMoverCleanupPanel::RebuildOrphans()
{
	OrphansBox->ClearChildren();
	if (Orphans.IsEmpty())
	{
		OrphansBox->AddSlot().AutoHeight()
		[
			MakeHint(AsText(FString::Printf(TEXT("None found (scanned %s)."), *FText::AsTime(LastScan, EDateTimeStyle::Short, FText::GetInvariantTimeZone()).ToString())))
		];
		return;
	}

	for (const AssetMover::FOrphanGroup& Group : Orphans)
	{
		FString Shown = Group.Directory;
		const int32 Marker = Shown.Find(TEXT("__External"));
		if (Marker != INDEX_NONE)
		{
			Shown.RightChopInline(Marker);
		}
		OrphansBox->AddSlot().AutoHeight()
		[
			MakeTableRow(Shown, FString::Printf(TEXT("%d files"), Group.Files), AssetMover::Text::FormatBytes(Group.Bytes))
		];
	}
	OrphansBox->AddSlot().AutoHeight().HAlign(HAlign_Right).Padding(0.f, 8.f, 0.f, 0.f)
	[
		MakeButton(FString::Printf(TEXT("Quarantine %d %s"), Orphans.Num(), Orphans.Num() == 1 ? TEXT("folder") : TEXT("folders")), [this]()
		{
			// Re-verify ownership at action time so a map restored since the scan never loses live actor files.
			const TArray<AssetMover::FOrphanGroup> FreshOrphans = AssetMover::FindOrphanedExternalFiles(true);
			AssetMover::FExactStringSet CurrentOrphanDirs;
			for (const AssetMover::FOrphanGroup& Group : FreshOrphans)
			{
				CurrentOrphanDirs.Add(Group.Directory);
			}
			TArray<FString> Directories;
			int32 SkippedNowOwned = 0;
			for (const AssetMover::FOrphanGroup& Group : Orphans)
			{
				if (CurrentOrphanDirs.Contains(Group.Directory))
				{
					Directories.Add(Group.Directory);
				}
				else
				{
					++SkippedNowOwned;
				}
			}
			if (Directories.IsEmpty())
			{
				NotifyDone(TEXT("Nothing quarantined: those folders now belong to existing maps or were already removed."), SNotificationItem::CS_None);
				Refresh();
				return;
			}
			FString QuarantineDir, Error;
			if (AssetMover::QuarantineDirectories(Directories, TEXT("Orphan scan from the editor"), QuarantineDir, Error))
			{
				const FString Note = SkippedNowOwned > 0
					? FString::Printf(TEXT(" (%d skipped because a map now owns them)"), SkippedNowOwned)
					: FString();
				NotifyDone(FString::Printf(TEXT("Moved %d folders to %s.%s"), Directories.Num(), *QuarantineDir, *Note), SNotificationItem::CS_Success);
			}
			else
			{
				NotifyDone(FString::Printf(TEXT("Some folders could not be moved: %s"), *Error), SNotificationItem::CS_Fail);
			}
			Refresh();
		}, true)
	];
}

void SAssetMoverCleanupPanel::RebuildQuarantines()
{
	QuarantinesBox->ClearChildren();
	const TArray<AssetMover::FQuarantineEntry> Entries = AssetMover::ListQuarantines();
	if (Entries.IsEmpty())
	{
		QuarantinesBox->AddSlot().AutoHeight()[ MakeHint(LOCTEXT("NoQuarantine", "Nothing in quarantine.")) ];
		return;
	}
	for (const AssetMover::FQuarantineEntry& Entry : Entries)
	{
		int32 Files = 0;
		int64 Bytes = 0;
		for (const AssetMover::FQuarantinedFolder& Folder : Entry.Folders)
		{
			Files += Folder.Files;
			Bytes += Folder.Bytes;
		}
		if (Entry.Folders.IsEmpty())
		{
			const AssetMover::FDirStats Stats = AssetMover::GetDirStats(Entry.Directory);
			Files = Stats.Files;
			Bytes = Stats.Bytes;
		}

		TSharedRef<SHorizontalBox> Buttons = SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().Padding(0.f, 0.f, 6.f, 0.f)
			[
				MakeButton(TEXT("Put back"), [this, Entry]()
				{
					int32 Restored = 0;
					FString Error;
					const bool bOk = AssetMover::RestoreQuarantine(Entry, Restored, Error);
					NotifyDone(bOk ? FString::Printf(TEXT("Put %d folders back."), Restored) : FString::Printf(TEXT("Put %d folders back. %s"), Restored, *Error),
						bOk ? SNotificationItem::CS_Success : SNotificationItem::CS_Fail);
					Refresh();
				}, false, !Entry.Folders.IsEmpty(), TEXT("Move these folders back to where they came from. A folder whose place is taken again stays here."))
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				MakeButton(TEXT("Delete..."), [this, Entry, Files]()
				{
					const FText Message = FText::Format(LOCTEXT("ConfirmDeleteQuarantine", "Delete {0} files in {1} for good?\n\nThis can't be undone."),
						FText::AsNumber(Files), AsText(Entry.Directory));
					if (FMessageDialog::Open(EAppMsgType::YesNo, Message, LOCTEXT("DeleteTitle", "Asset Mover")) == EAppReturnType::Yes)
					{
						FString Error;
						if (!AssetMover::DeleteDirectory(Entry.Directory, Error))
						{
							NotifyDone(Error, SNotificationItem::CS_Fail);
						}
						Refresh();
					}
				})
			];

		QuarantinesBox->AddSlot().AutoHeight()
		[
			MakeTableRow(Entry.Reason.IsEmpty() ? FPaths::GetCleanFilename(Entry.Directory) : Entry.Reason,
				FString::Printf(TEXT("%s \u00B7 %d files"), *FormatWhen(Entry.CreatedUtc), Files),
				AssetMover::Text::FormatBytes(Bytes), Buttons)
		];
	}
}

void SAssetMoverCleanupPanel::RebuildBackups()
{
	BackupsBox->ClearChildren();
	int32 Count = 0;
	for (const FString& JobId : AssetMover::ListJobIds())
	{
		FAssetMoverReport Report;
		if (!AssetMover::LoadJson(Report, AssetMover::GetJobDirectory(JobId) / TEXT("report.json"))
			|| Report.BackupDir.IsEmpty() || !IFileManager::Get().DirectoryExists(*Report.BackupDir))
		{
			continue;
		}
		++Count;
		const bool bRunning = AssetMover::IsJobRunning(JobId);
		// A rollback that has not finished still needs its backup.
		const bool bUnfinished = bRunning || !AssetMover::Text::IsFinishedStatus(Report.Status) || AssetMover::Text::CanResume(Report)
			|| (AssetMover::Text::IsRollback(Report) && Report.Status != TEXT("rolled_back"));
		const FString BackupDir = Report.BackupDir;
		FString OwnershipReason;
		const bool bOwnedByProject = AssetMover::IsBackupOwnedByCurrentProject(Report, OwnershipReason);
		const bool bCanDelete = !bUnfinished && bOwnedByProject;
		const FString DisabledTip = bUnfinished
			? FString(TEXT("A backup can't be deleted while its move is unfinished."))
			: (!bOwnedByProject ? OwnershipReason : FString());
		const int64 Bytes = AssetMover::GetDirStats(BackupDir).Bytes;

		TSharedRef<SHorizontalBox> Buttons = SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().Padding(0.f, 0.f, 6.f, 0.f)
			[
				MakeButton(TEXT("Open"), [BackupDir]() { FPlatformProcess::ExploreFolder(*BackupDir); })
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				MakeButton(TEXT("Delete..."), [this, BackupDir, Report, JobId]()
				{
					// Checked on click and again after the confirmation: the folder's asset-mover-backup.txt marker or the job's state
					// may have changed since the list was built (or while the dialog was open), and a backup that names another job or
					// project is never deleted from here.
					auto RefuseIfNotDeletable = [this, &Report, &JobId]()
					{
						FString RefuseReason;
						if (AssetMover::IsJobRunning(JobId))
						{
							RefuseReason = TEXT("A backup can't be deleted while its move is unfinished.");
						}
						else if (!AssetMover::IsBackupOwnedByCurrentProject(Report, RefuseReason))
						{
							if (RefuseReason.IsEmpty())
							{
								RefuseReason = TEXT("This backup does not belong to this job and project, so it was not deleted.");
							}
						}
						else
						{
							return false;
						}
						NotifyDone(RefuseReason, SNotificationItem::CS_Fail);
						Refresh();
						return true;
					};
					if (RefuseIfNotDeletable())
					{
						return;
					}
					const FText Message = FText::Format(LOCTEXT("ConfirmDeleteBackup", "Delete the backup of {0} at:\n{1}\n\nThe move can't be restored afterwards. This can't be undone."),
						AsText(Report.Job.Source), AsText(BackupDir));
					if (FMessageDialog::Open(EAppMsgType::YesNo, Message, LOCTEXT("DeleteTitle", "Asset Mover")) == EAppReturnType::Yes)
					{
						if (RefuseIfNotDeletable())
						{
							return;
						}
						FString Error;
						if (!AssetMover::DeleteDirectoryNoFollow(BackupDir, Error))
						{
							NotifyDone(Error, SNotificationItem::CS_Fail);
						}
						Refresh();
					}
				}, false, bCanDelete, DisabledTip)
			];

		BackupsBox->AddSlot().AutoHeight()
		[
			MakeTableRow(FString::Printf(TEXT("%s \u2192 %s"), *Report.Job.Source, *Report.Job.Destination),
				FString::Printf(TEXT("%s \u00B7 %s"), *FormatWhen(Report.StartedUtc), *AssetMover::Text::GetStatusLabel(Report.Status)),
				AssetMover::Text::FormatBytes(Bytes), Buttons)
		];
	}
	if (Count == 0)
	{
		BackupsBox->AddSlot().AutoHeight()[ MakeHint(LOCTEXT("NoBackups", "No backups.")) ];
	}
}

// Window -------------------------------------------------------------------------------------------------------------

void SAssetMoverWindow::Construct(const FArguments& InArgs)
{
	ChildSlot
	[
		SNew(SBorder)
		.BorderImage(FAppStyle::GetBrush("Brushes.Panel"))
		.Padding(0.f)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(SBorder)
				.BorderImage(FAppStyle::GetBrush("Brushes.Header"))
				.Padding(FMargin(16.f, 8.f))
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().AutoWidth()
					[
						SNew(SSegmentedControl<EAssetMoverPage>)
						.Value_Lambda([this]() { return Page; })
						.OnValueChanged_Lambda([this](EAssetMoverPage NewPage) { ShowPage(NewPage); })
						+ SSegmentedControl<EAssetMoverPage>::Slot(EAssetMoverPage::Move).Text(LOCTEXT("MoveTab", "Move"))
						+ SSegmentedControl<EAssetMoverPage>::Slot(EAssetMoverPage::History).Text(LOCTEXT("HistoryTab", "History"))
						+ SSegmentedControl<EAssetMoverPage>::Slot(EAssetMoverPage::Cleanup).Text(LOCTEXT("CleanupTab", "Cleanup"))
					]
					+ SHorizontalBox::Slot().FillWidth(1.f)
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
					[
						SNew(SHyperlink)
						.Text(LOCTEXT("Settings", "Settings"))
						.OnNavigate_Lambda([]() { FAssetMoverEditor::OpenSettings(); })
					]
				]
			]
			+ SVerticalBox::Slot().FillHeight(1.f)
			[
				SNew(SWidgetSwitcher)
				.WidgetIndex_Lambda([this]() { return static_cast<int32>(Page); })
				+ SWidgetSwitcher::Slot()[ SAssignNew(MovePanel, SAssetMoverMovePanel) ]
				+ SWidgetSwitcher::Slot()[ SAssignNew(HistoryPanel, SAssetMoverHistoryPanel, this) ]
				+ SWidgetSwitcher::Slot()[ SAssignNew(CleanupPanel, SAssetMoverCleanupPanel) ]
			]
		]
	];
}

void SAssetMoverWindow::ShowPage(EAssetMoverPage NewPage)
{
	if (NewPage != Page)
	{
		// Other pages may be out of date: a move finished, or files were quarantined.
		if (NewPage == EAssetMoverPage::History)
		{
			HistoryPanel->Refresh();
		}
		else if (NewPage == EAssetMoverPage::Cleanup)
		{
			CleanupPanel->Refresh();
		}
	}
	Page = NewPage;
}

void SAssetMoverWindow::ShowMove(const FString& SourcePath, const FString& Destination)
{
	Page = EAssetMoverPage::Move;
	MovePanel->SetSource(SourcePath, Destination);
}

void SAssetMoverWindow::ShowJob(const FString& JobId)
{
	Page = EAssetMoverPage::History;
	HistoryPanel->Select(JobId);
}

#undef LOCTEXT_NAMESPACE
