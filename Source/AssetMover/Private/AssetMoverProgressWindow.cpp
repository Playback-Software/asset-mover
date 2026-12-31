#include "AssetMoverProgressWindow.h"

#include "AssetMoverCore.h"
#include "AssetMoverRetry.h"
#include "AssetMoverLog.h"
#include "AssetMoverText.h"
#include "AssetMoverWidgets.h"
#include "Async/TaskGraphInterfaces.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/PlatformApplicationMisc.h"
#include "HAL/PlatformProcess.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/ScopeLock.h"
#include "StandaloneRenderer.h"
#include "Styling/AppStyle.h"
#include "Styling/CoreStyle.h"
#include "Styling/StyleColors.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SExpandableArea.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SWidgetSwitcher.h"
#include "Widgets/Notifications/SProgressBar.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SOverlay.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"

#if PLATFORM_LINUX
#include <dlfcn.h>
#endif

using AssetMover::Widgets::AsText;

namespace
{
	/** Keeps the last lines Asset Mover logged, for the window's Details section. */
	class FLogTail : public FOutputDevice
	{
	public:
		virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (Category != LogAssetMover.GetCategoryName())
			{
				return;
			}
			FScopeLock Lock(&CriticalSection);
			Lines.Add(Text);
			if (Lines.Num() > 400)
			{
				Lines.RemoveAt(0, Lines.Num() - 400);
			}
			bChanged = true;
		}

		virtual bool CanBeUsedOnAnyThread() const override { return true; }
		virtual bool CanBeUsedOnMultipleThreads() const override { return true; }

		bool TakeIfChanged(FString& OutText)
		{
			FScopeLock Lock(&CriticalSection);
			if (!bChanged)
			{
				return false;
			}
			bChanged = false;
			OutText = FString::Join(Lines, TEXT("\n"));
			return true;
		}

	private:
		FCriticalSection CriticalSection;
		TArray<FString> Lines;
		bool bChanged = false;
	};

	enum class EOverlay : uint8
	{
		None,
		ConfirmClose,
		ConfirmRestore,
	};

	FString FormatElapsed(double Seconds)
	{
		const int32 Total = FMath::Max(0, FMath::FloorToInt(Seconds));
		return Total >= 3600
			? FString::Printf(TEXT("%d:%02d:%02d"), Total / 3600, (Total / 60) % 60, Total % 60)
			: FString::Printf(TEXT("%d:%02d"), Total / 60, Total % 60);
	}

	/** On Linux the swap waits for vsync, and Wayland compositors give hidden windows about one frame a second. */
	void DisableVsyncForCurrentContext()
	{
#if PLATFORM_LINUX
		// Every engine module links SDL statically; the copy that made the window is the one in global scope.
		using FSetSwapInterval = bool (*)(int);
		if (const FSetSwapInterval SetSwapInterval = reinterpret_cast<FSetSwapInterval>(dlsym(RTLD_DEFAULT, "SDL_GL_SetSwapInterval")))
		{
			SetSwapInterval(0);
		}
#endif
	}
}

struct FAssetMoverProgressWindow::FPrivate
{
	FString JobId;
	FString Operation;
	FString JobDir;
	FAssetMoverJob Job;
	FAssetMoverProgress Progress;
	FAssetMoverReport Report;

	TSharedPtr<SWindow> Window;
	TSharedPtr<SAssetMoverStageList> StageList;
	TSharedPtr<SAssetMoverFindings> Findings;
	TSharedPtr<STextBlock> LogText;
	TSharedPtr<SScrollBox> LogScroll;

	FLogTail LogTail;
	bool bOwnsSlate = false;
	bool bSwapIntervalSet = false;
	bool bHidden = false;
	bool bFinished = false;
	bool bDone = false;
	bool bCountdown = false;
	EOverlay Overlay = EOverlay::None;
	EAssetMoverFollowUp FollowUp = EAssetMoverFollowUp::None;
	double StartTime = FPlatformTime::Seconds();
	double FinishTime = 0.0;
	double CountdownEnd = 0.0;
	double LastPump = 0.0;

	bool IsRestore() const { return Operation == TEXT("rollback"); }

	const TArray<FString>& StageNames() const
	{
		return IsRestore() ? AssetMover::Text::GetRollbackStageNames() : AssetMover::Text::GetMoveStageNames();
	}

	void RefreshStages()
	{
		if (StageList)
		{
			StageList->SetStages(StageNames(), Report.Stages, bFinished ? FString() : Progress.Stage);
		}
	}

	bool IsSuccess() const
	{
		return Report.Status == TEXT("succeeded") || Report.Status == TEXT("succeeded_with_warnings") || Report.Status == TEXT("rolled_back")
			|| Report.Status == TEXT("dry_run");
	}

	FString GetTitle() const
	{
		const FString Name = AssetMover::Text::ShortName(Job.Source);
		if (bFinished)
		{
			return Name;
		}
		if (IsRestore())
		{
			return FString::Printf(TEXT("Putting %s back from the backup"), *Name);
		}
		return FString::Printf(TEXT("Moving %s"), *Name);
	}

	/** One line per running worker, from the live diagnostics. Only shows what the wait loop already sees; it changes nothing. */
	FString DescribeWorkers() const
	{
		TArray<FString> Lines;
		for (int32 Index = 0; Index < Progress.Workers.Num() && Index < 3; ++Index)
		{
			Lines.Add(AssetMover::Diagnostics::Describe(Progress.Workers[Index]));
		}
		if (Progress.Workers.Num() > 3)
		{
			Lines.Add(FString::Printf(TEXT("and %d more workers"), Progress.Workers.Num() - 3));
		}
		return FString::Join(Lines, TEXT("\n"));
	}

	/** Opens the log of the worker that has run longest, or the job's logs folder when none is running. */
	void OpenWorkerLog() const
	{
		const FAssetMoverWorkerDiagnostics* Longest = nullptr;
		for (const FAssetMoverWorkerDiagnostics& Worker : Progress.Workers)
		{
			if (!Longest || Worker.ElapsedSeconds > Longest->ElapsedSeconds)
			{
				Longest = &Worker;
			}
		}
		if (Longest && !Longest->LogPath.IsEmpty() && FPaths::FileExists(Longest->LogPath))
		{
			FPlatformProcess::LaunchFileInDefaultExternalApplication(*Longest->LogPath);
		}
		else
		{
			FPlatformProcess::ExploreFolder(*(JobDir / TEXT("logs")));
		}
	}

	TSharedRef<SWidget> BuildRunningBody()
	{
		return SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 4.f)
			[
				SNew(STextBlock)
				.Font(FCoreStyle::GetDefaultFontStyle("Bold", 15))
				.Text_Lambda([this]() { return AsText(Progress.StageLabel.IsEmpty() ? FString(TEXT("Starting")) : Progress.StageLabel); })
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 2.f)
			[
				SNew(STextBlock)
				.AutoWrapText(true)
				.Text_Lambda([this]() { return AsText(Progress.Message); })
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 12.f)
			[
				SNew(STextBlock)
				.Font(FCoreStyle::GetDefaultFontStyle("Mono", 9))
				.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.OverflowPolicy(ETextOverflowPolicy::MiddleEllipsis)
				.Text_Lambda([this]() { return AsText(Progress.Current); })
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)
			[
				SNew(SBox).HeightOverride(10.f)
				[
					SNew(SProgressBar)
					.Percent_Lambda([this]() { return TOptional<float>(Progress.Overall); })
				]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 16.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f)
				[
					SNew(STextBlock)
					.ColorAndOpacity(FSlateColor::UseSubduedForeground())
					.Text_Lambda([this]()
					{
						return AsText(FString::Printf(TEXT("Step %d of %d \u00B7 %d%% overall"), FMath::Max(1, Progress.StageIndex),
							FMath::Max(1, Progress.StageCount), FMath::RoundToInt(Progress.Overall * 100.f)));
					})
				]
				+ SHorizontalBox::Slot().AutoWidth()
				[
					SNew(STextBlock)
					.ColorAndOpacity(FSlateColor::UseSubduedForeground())
					.Text_Lambda([this]() { return AsText(FormatElapsed(FPlatformTime::Seconds() - StartTime) + TEXT(" elapsed")); })
				]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 12.f)
			[
				SNew(SHorizontalBox)
				.Visibility_Lambda([this]() { return Progress.Workers.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.AutoWrapText(true)
					.ColorAndOpacity(FSlateColor::UseSubduedForeground())
					.Text_Lambda([this]() { return AsText(DescribeWorkers()); })
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
				[
					MakeButton(TEXT("Open worker log"), [this]() { OpenWorkerLog(); })
				]
			]
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(SBorder)
				.BorderImage(AssetMover::Widgets::GetRecessedBrush())
				.Padding(12.f)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Top).Padding(0.f, 1.f, 10.f, 0.f)
					[
						SNew(SImage).Image(FAppStyle::GetBrush("Icons.InfoWithColor"))
					]
					+ SHorizontalBox::Slot().FillWidth(1.f)
					[
						SNew(STextBlock)
						.AutoWrapText(true)
						.Text_Lambda([this]()
						{
							return AsText(FString::Printf(TEXT("Your editor is closed while files move. Don't shut down your computer. Closing this window asks first; the work keeps going either way.%s"),
								Job.bRelaunchEditor ? TEXT(" The editor reopens when it's done.") : TEXT("")));
						})
					]
				]
			];
	}

	/** What state the project is in for a run that didn't finish; what was done for one that did. */
	FString GetStateText() const
	{
		const FString State = AssetMover::Text::GetProjectState(Report);
		return State.IsEmpty() ? AssetMover::Text::GetResultSummary(Report) : State;
	}

	TSharedRef<SWidget> BuildFinishedBody()
	{
		return SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 8.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Top).Padding(0.f, 2.f, 10.f, 0.f)
				[
					SNew(SImage)
					.Image_Lambda([this]()
					{
						return IsSuccess()
							? FAppStyle::GetBrush(Report.Status == TEXT("succeeded_with_warnings") ? "Icons.WarningWithColor.Large" : "Icons.SuccessWithColor.Large")
							: FAppStyle::GetBrush(Report.Status == TEXT("stopped") ? "Icons.WarningWithColor.Large" : "Icons.ErrorWithColor.Large");
					})
				]
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.AutoWrapText(true)
					.Font(FCoreStyle::GetDefaultFontStyle("Bold", 14))
					.Text_Lambda([this]() { return AsText(AssetMover::Text::GetHeadline(Report)); })
				]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 12.f)
			[
				SNew(STextBlock)
				.AutoWrapText(true)
				.Visibility_Lambda([this]() { return GetStateText().IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
				.Text_Lambda([this]() { return AsText(GetStateText()); })
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 6.f)
			[
				SNew(STextBlock)
				.Font(FCoreStyle::GetDefaultFontStyle("Bold", 10))
				.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.Text(AsText(TEXT("WHAT TO LOOK AT")))
			]
			+ SVerticalBox::Slot().FillHeight(1.f)
			[
				SNew(SScrollBox)
				+ SScrollBox::Slot()
				[
					SAssignNew(Findings, SAssetMoverFindings)
				]
			];
	}

	TSharedRef<SWidget> MakeButton(const FString& Label, TFunction<void()> OnClick, bool bPrimary = false, TAttribute<EVisibility> Visibility = EVisibility::Visible)
	{
		return SNew(SBox).Padding(FMargin(6.f, 0.f, 0.f, 0.f)).Visibility(Visibility)
			[
				SNew(SButton)
				.ButtonStyle(FAppStyle::Get(), bPrimary ? "PrimaryButton" : "Button")
				.ContentPadding(FMargin(12.f, 5.f))
				.OnClicked_Lambda([OnClick]() { OnClick(); return FReply::Handled(); })
				[
					SNew(STextBlock).Text(AsText(Label))
				]
			];
	}

	TSharedRef<SWidget> BuildFooter(FAssetMoverProgressWindow& Owner)
	{
		auto Finished = [this]() { return bFinished ? EVisibility::Visible : EVisibility::Collapsed; };
		auto Running = [this]() { return bFinished ? EVisibility::Collapsed : EVisibility::Visible; };

		return SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
			[
				SNew(STextBlock)
				.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.Text_Lambda([this, &Owner]()
				{
					if (bFinished && bCountdown)
					{
						return AsText(FString::Printf(TEXT("Opening the editor in %d s"), FMath::Max(0, FMath::CeilToInt32(CountdownEnd - FPlatformTime::Seconds()))));
					}
					if (!bFinished && Owner.bStopRequested)
					{
						return AsText(TEXT("Stopping after this step. You can resume later."));
					}
					return FText::GetEmpty();
				})
			]
			// While running.
			+ SHorizontalBox::Slot().AutoWidth()
			[
				SNew(SBox).Visibility_Lambda(Running)
				[
					SNew(SButton)
					.ContentPadding(FMargin(12.f, 5.f))
					.IsEnabled_Lambda([&Owner]() { return !Owner.bStopRequested; })
					.OnClicked_Lambda([&Owner]() { Owner.bStopRequested = true; return FReply::Handled(); })
					[
						SNew(STextBlock).Text_Lambda([&Owner]() { return AsText(Owner.bStopRequested ? TEXT("Stopping...") : TEXT("Stop after this step")); })
					]
				]
			]
			// When finished.
			+ SHorizontalBox::Slot().AutoWidth()
			[
				MakeButton(TEXT("Open report"), [this]() { FPlatformProcess::LaunchFileInDefaultExternalApplication(*(JobDir / TEXT("report.md"))); }, false, TAttribute<EVisibility>::CreateLambda(Finished))
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				MakeButton(TEXT("Open job folder"), [this]() { FPlatformProcess::ExploreFolder(*JobDir); }, false, TAttribute<EVisibility>::CreateLambda(Finished))
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				MakeButton(TEXT("Restore from backup"), [this]() { bCountdown = false; Overlay = EOverlay::ConfirmRestore; }, false,
					TAttribute<EVisibility>::CreateLambda([this]()
					{
						return bFinished && !IsSuccess() && AssetMover::Text::CanRestore(Report) ? EVisibility::Visible : EVisibility::Collapsed;
					}))
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				MakeButton(TEXT("Resume"), [this]() { FollowUp = EAssetMoverFollowUp::Resume; bDone = true; }, true,
					TAttribute<EVisibility>::CreateLambda([this]()
					{
						return bFinished && !IsRestore() && AssetMover::Text::CanResume(Report) ? EVisibility::Visible : EVisibility::Collapsed;
					}))
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				MakeButton(TEXT("Stay here"), [this]() { bCountdown = false; }, false,
					TAttribute<EVisibility>::CreateLambda([this]() { return bFinished && bCountdown ? EVisibility::Visible : EVisibility::Collapsed; }))
			]
			// Done: the main action after a clean finish, a plain one beside Resume and Restore.
			+ SHorizontalBox::Slot().AutoWidth()
			[
				MakeButton(Job.bRelaunchEditor ? TEXT("Open the editor") : TEXT("Close"), [this]() { bDone = true; }, true,
					TAttribute<EVisibility>::CreateLambda([this]() { return bFinished && IsSuccess() ? EVisibility::Visible : EVisibility::Collapsed; }))
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				MakeButton(Job.bRelaunchEditor ? TEXT("Open the editor") : TEXT("Close"), [this]() { bDone = true; }, false,
					TAttribute<EVisibility>::CreateLambda([this]() { return bFinished && !IsSuccess() ? EVisibility::Visible : EVisibility::Collapsed; }))
			];
	}

	TSharedRef<SWidget> BuildOverlay(FAssetMoverProgressWindow& Owner)
	{
		return SNew(SBorder)
			.Visibility_Lambda([this]() { return Overlay == EOverlay::None ? EVisibility::Collapsed : EVisibility::Visible; })
			.BorderImage(FAppStyle::GetBrush("WhiteBrush"))
			.BorderBackgroundColor(FLinearColor(0.f, 0.f, 0.f, 0.6f))
			.HAlign(HAlign_Center)
			.VAlign(VAlign_Center)
			[
				SNew(SBox).WidthOverride(480.f)
				[
					SNew(SBorder)
					.BorderImage(AssetMover::Widgets::GetPanelBrush())
					.Padding(20.f)
					[
						SNew(SVerticalBox)
						+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 8.f)
						[
							SNew(STextBlock)
							.Font(FCoreStyle::GetDefaultFontStyle("Bold", 13))
							.Text_Lambda([this]()
							{
								return AsText(Overlay == EOverlay::ConfirmRestore ? TEXT("Put everything back as it was?") : TEXT("Close the progress window?"));
							})
						]
						+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 0.f, 0.f, 16.f)
						[
							SNew(STextBlock)
							// A fixed width: the overlay starts collapsed, so wrapping to the allotted width lags a frame.
							.WrapTextAt(440.f)
							.Text_Lambda([this]()
							{
								if (Overlay == EOverlay::ConfirmRestore)
								{
									return AsText(FString::Printf(TEXT("The moved copy is set aside in this job's rollback folder (nothing is deleted), the backup is copied back to %s, and the redirects this move added are removed. Anything you saved since the move that points at %s will need fixing."),
										*Job.Source, *Job.Destination));
								}
								return AsText(FString::Printf(TEXT("The work keeps going without the window. %s The report will be in Saved/AssetMover/Jobs/%s."),
									Job.bRelaunchEditor ? TEXT("The editor reopens when it's done.") : TEXT("Nothing else happens when it's done."), *JobId));
							})
						]
						+ SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Right)
						[
							SNew(SHorizontalBox)
							+ SHorizontalBox::Slot().AutoWidth()
							[
								MakeButton(TEXT("Keep watching"), [this]() { Overlay = EOverlay::None; }, false,
									TAttribute<EVisibility>::CreateLambda([this]() { return Overlay == EOverlay::ConfirmClose ? EVisibility::Visible : EVisibility::Collapsed; }))
							]
							+ SHorizontalBox::Slot().AutoWidth()
							[
								MakeButton(TEXT("Stop after this step"), [this, &Owner]() { Owner.bStopRequested = true; Overlay = EOverlay::None; }, false,
									TAttribute<EVisibility>::CreateLambda([this]() { return Overlay == EOverlay::ConfirmClose ? EVisibility::Visible : EVisibility::Collapsed; }))
							]
							+ SHorizontalBox::Slot().AutoWidth()
							[
								MakeButton(TEXT("Hide the window"), [this]()
								{
									Overlay = EOverlay::None;
									bHidden = true;
									if (Window)
									{
										Window->HideWindow();
									}
								}, true, TAttribute<EVisibility>::CreateLambda([this]() { return Overlay == EOverlay::ConfirmClose ? EVisibility::Visible : EVisibility::Collapsed; }))
							]
							+ SHorizontalBox::Slot().AutoWidth()
							[
								MakeButton(TEXT("Cancel"), [this]() { Overlay = EOverlay::None; }, false,
									TAttribute<EVisibility>::CreateLambda([this]() { return Overlay == EOverlay::ConfirmRestore ? EVisibility::Visible : EVisibility::Collapsed; }))
							]
							+ SHorizontalBox::Slot().AutoWidth()
							[
								MakeButton(TEXT("Restore from backup"), [this]() { Overlay = EOverlay::None; FollowUp = EAssetMoverFollowUp::Restore; bDone = true; }, true,
									TAttribute<EVisibility>::CreateLambda([this]() { return Overlay == EOverlay::ConfirmRestore ? EVisibility::Visible : EVisibility::Collapsed; }))
							]
						]
					]
				]
			];
	}

	void Build(FAssetMoverProgressWindow& Owner)
	{
		TSharedPtr<SWidgetSwitcher> Body;
		Window = SNew(SWindow)
			.Title(AsText(TEXT("Asset Mover")))
			.ClientSize(FVector2D(820.f, 600.f))
			.MinWidth(640.f)
			.MinHeight(480.f)
			.SizingRule(ESizingRule::UserSized)
			.SupportsMaximize(true)
			.SupportsMinimize(true)
			[
				SNew(SOverlay)
				+ SOverlay::Slot()
				[
					SNew(SBorder)
					.BorderImage(FAppStyle::GetBrush("Brushes.Panel"))
					.Padding(0.f)
					[
						SNew(SVerticalBox)
						// Header
						+ SVerticalBox::Slot().AutoHeight()
						[
							SNew(SBorder)
							.BorderImage(FAppStyle::GetBrush("Brushes.Header"))
							.Padding(FMargin(20.f, 14.f))
							[
								SNew(SHorizontalBox)
								+ SHorizontalBox::Slot().FillWidth(1.f)
								[
									SNew(SVerticalBox)
									+ SVerticalBox::Slot().AutoHeight()
									[
										SNew(STextBlock)
										.Font(FCoreStyle::GetDefaultFontStyle("Bold", 16))
										.Text_Lambda([this]() { return AsText(GetTitle()); })
									]
									+ SVerticalBox::Slot().AutoHeight().Padding(0.f, 2.f, 0.f, 0.f)
									[
										SNew(STextBlock)
										.ColorAndOpacity(FSlateColor::UseSubduedForeground())
										.Text(AsText(FString::Printf(TEXT("%s  \u2192  %s"), *Job.Source, *Job.Destination)))
									]
								]
								+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
								[
									SNew(SBox).Visibility_Lambda([this]() { return bFinished ? EVisibility::Visible : EVisibility::Collapsed; })
									[
										SNew(SBorder)
										.BorderImage(FAppStyle::GetBrush("Brushes.Transparent"))
										.Padding(0.f)
										[
											SNew(STextBlock)
											.Font(FCoreStyle::GetDefaultFontStyle("Bold", 10))
											.ColorAndOpacity_Lambda([this]() { return AssetMover::Widgets::GetStatusColor(Report.Status); })
											.Text_Lambda([this]() { return AsText(AssetMover::Text::GetStatusLabel(Report.Status)); })
										]
									]
								]
							]
						]
						// Steps and the current step
						+ SVerticalBox::Slot().FillHeight(1.f).Padding(20.f, 16.f, 20.f, 8.f)
						[
							SNew(SHorizontalBox)
							+ SHorizontalBox::Slot().AutoWidth().Padding(0.f, 0.f, 24.f, 0.f)
							[
								SNew(SBox).WidthOverride(220.f)
								[
									SAssignNew(StageList, SAssetMoverStageList)
								]
							]
							+ SHorizontalBox::Slot().FillWidth(1.f)
							[
								SAssignNew(Body, SWidgetSwitcher)
								.WidgetIndex_Lambda([this]() { return bFinished ? 1 : 0; })
								+ SWidgetSwitcher::Slot()[ BuildRunningBody() ]
								+ SWidgetSwitcher::Slot()[ BuildFinishedBody() ]
							]
						]
						// Log
						+ SVerticalBox::Slot().AutoHeight().Padding(20.f, 0.f, 20.f, 8.f)
						[
							SNew(SExpandableArea)
							.InitiallyCollapsed(true)
							.AreaTitle(AsText(TEXT("Details")))
							.BorderImage(AssetMover::Widgets::GetRecessedBrush())
							.BodyContent()
							[
								SNew(SBox).HeightOverride(160.f)
								[
									SAssignNew(LogScroll, SScrollBox)
									+ SScrollBox::Slot()
									[
										SAssignNew(LogText, STextBlock)
										.Font(FCoreStyle::GetDefaultFontStyle("Mono", 8))
									]
								]
							]
						]
						// Footer
						+ SVerticalBox::Slot().AutoHeight()
						[
							SNew(SBorder)
							.BorderImage(FAppStyle::GetBrush("Brushes.Header"))
							.Padding(FMargin(20.f, 10.f))
							[
								BuildFooter(Owner)
							]
						]
					]
				]
				+ SOverlay::Slot()
				[
					BuildOverlay(Owner)
				]
			];

		// Closing the window never stops the run: while it works, ask; once it is over, closing means done.
		Window->SetRequestDestroyWindowOverride(FRequestDestroyWindowOverride::CreateLambda([this](const TSharedRef<SWindow>&)
		{
			if (bFinished)
			{
				bDone = true;
			}
			else
			{
				Overlay = EOverlay::ConfirmClose;
			}
		}));
		RefreshStages();
	}
};

FAssetMoverProgressWindow::FAssetMoverProgressWindow()
	: Private(MakeUnique<FPrivate>())
{
}

FAssetMoverProgressWindow::~FAssetMoverProgressWindow()
{
	Close();
}

TSharedPtr<FAssetMoverProgressWindow> FAssetMoverProgressWindow::Create(const FString& JobId, const FString& Operation, const FAssetMoverJob& Job, FString& OutError)
{
#if PLATFORM_LINUX
	if (FPlatformMisc::GetEnvironmentVariable(TEXT("DISPLAY")).IsEmpty() && FPlatformMisc::GetEnvironmentVariable(TEXT("WAYLAND_DISPLAY")).IsEmpty())
	{
		OutError = TEXT("There is no display (neither DISPLAY nor WAYLAND_DISPLAY is set).");
		return nullptr;
	}
#endif

	TSharedPtr<FAssetMoverProgressWindow> Result = MakeShareable(new FAssetMoverProgressWindow());
	FPrivate& P = *Result->Private;
	P.JobId = JobId;
	P.Operation = Operation;
	P.JobDir = AssetMover::GetJobDirectory(JobId);
	P.Job = Job;
	P.Report.Job = Job;
	P.Report.Status = TEXT("running");

	// Commandlets report that they can never render, which makes Slate create no OS window and draw nothing. This is
	// the switch -AllowCommandletRendering sets at startup; set now, after startup, the engine's own renderer stays
	// off and only Slate's lightweight standalone renderer draws.
	PRIVATE_GAllowCommandletRendering = true;

	if (!FSlateApplication::IsInitialized())
	{
#if PLATFORM_LINUX
		// When SDL cannot start, the engine exits the process instead of returning an error, so try it first.
		if (!FPlatformApplicationMisc::InitSDL())
		{
			PRIVATE_GAllowCommandletRendering = false;
			OutError = TEXT("SDL could not open the display.");
			return nullptr;
		}
#endif
		FSlateApplication::InitHighDPI(false);
		FSlateApplication::Create(MakeShareable(FPlatformApplicationMisc::CreateApplication()));
		// Quiet: no message box on failure, which would wait forever in an unattended run.
		if (!FSlateApplication::Get().InitializeRenderer(GetStandardStandaloneRenderer(), true))
		{
			FSlateApplication::Shutdown();
			PRIVATE_GAllowCommandletRendering = false;
			OutError = TEXT("The graphics driver could not start a renderer for the window.");
			return nullptr;
		}
		P.bOwnsSlate = true;
	}
	FSlateApplication::InitializeCoreStyle();
	// The standalone setup asks the engine to exit when its last window closes; the run decides that here.
	FSlateApplication::Get().SetExitRequestedHandler(FSimpleDelegate::CreateLambda([]() {}));

	GLog->AddOutputDevice(&P.LogTail);
	P.Build(*Result);
	FSlateApplication::Get().AddWindow(P.Window.ToSharedRef());
	Result->Tick();
	Result->Tick();

	FFileHelper::SaveStringToFile(FString::Printf(TEXT("%u"), FPlatformProcess::GetCurrentProcessId()), *(P.JobDir / TEXT("window-ready")));
	UE_LOG(LogAssetMover, Display, TEXT("Progress window open."));
	return Result;
}

void FAssetMoverProgressWindow::Tick()
{
	FPrivate& P = *Private;
	if (!P.Window.IsValid())
	{
		return;
	}
	const double Now = FPlatformTime::Seconds();
	if (P.bHidden)
	{
		// Nothing to draw, but the window system still needs its messages handled (on SDL, the hide itself is one).
		if (Now - P.LastPump >= 0.5)
		{
			P.LastPump = Now;
			FSlateApplication::Get().PumpMessages();
		}
		return;
	}
	if (Now - P.LastPump < 1.0 / 30.0)
	{
		return;
	}
	P.LastPump = Now;

	FString Log;
	if (P.LogTail.TakeIfChanged(Log) && P.LogText)
	{
		P.LogText->SetText(FText::FromString(Log));
		P.LogScroll->ScrollToEnd();
	}
	if (P.bFinished && P.bCountdown && Now >= P.CountdownEnd)
	{
		P.bDone = true;
	}

	FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
	FSlateApplication::Get().PumpMessages();
	FSlateApplication::Get().Tick();
	++GFrameCounter;

	if (!P.bSwapIntervalSet)
	{
		// The window's GL context is current after its first frame.
		DisableVsyncForCurrentContext();
		P.bSwapIntervalSet = true;
	}
}

void FAssetMoverProgressWindow::OnProgress(const FAssetMoverProgress& InProgress)
{
	FPrivate& P = *Private;
	const bool bStageChanged = P.Progress.Stage != InProgress.Stage;
	P.Progress = InProgress;
	if (bStageChanged)
	{
		P.RefreshStages();
	}
}

void FAssetMoverProgressWindow::OnReport(const FAssetMoverReport& InReport)
{
	Private->Report = InReport;
	Private->RefreshStages();
}

EAssetMoverFollowUp FAssetMoverProgressWindow::OnFinished(const FAssetMoverReport& InReport)
{
	FPrivate& P = *Private;
	P.Report = InReport;
	P.bFinished = true;
	P.FinishTime = FPlatformTime::Seconds();
	P.Overlay = EOverlay::None;
	P.RefreshStages();
	if (P.Findings)
	{
		P.Findings->SetFindings(AssetMover::Text::DescribeFindings(P.Report));
	}
	if (P.bHidden || !P.Window.IsValid())
	{
		Close();
		return EAssetMoverFollowUp::None;
	}

	// After a clean finish the editor reopens on its own; after a problem it waits, so nothing is missed.
	P.bCountdown = P.Job.bRelaunchEditor && P.IsSuccess() && P.Report.Status != TEXT("succeeded_with_warnings");
	P.CountdownEnd = FPlatformTime::Seconds() + 10.0;
	P.Window->BringToFront(true);

	while (!P.bDone && !IsEngineExitRequested())
	{
		Tick();
		FPlatformProcess::Sleep(0.01f);
	}
	const EAssetMoverFollowUp Result = P.FollowUp;
	Close();
	return Result;
}

void FAssetMoverProgressWindow::Close()
{
	FPrivate& P = *Private;
	if (GLog)
	{
		GLog->RemoveOutputDevice(&P.LogTail);
	}
	if (P.Window.IsValid())
	{
		// Only meaningful while the editor waits to close; a later run in this job writes its own.
		IFileManager::Get().Delete(*(P.JobDir / TEXT("window-ready")), false, true, true);
		P.Window->SetRequestDestroyWindowOverride(FRequestDestroyWindowOverride());
		P.Window->RequestDestroyWindow();
		P.Window.Reset();
		if (FSlateApplication::IsInitialized())
		{
			FSlateApplication::Get().Tick();
		}
	}
	P.StageList.Reset();
	P.Findings.Reset();
	P.LogText.Reset();
	P.LogScroll.Reset();
	if (P.bOwnsSlate && FSlateApplication::IsInitialized())
	{
		FSlateApplication::Shutdown();
		P.bOwnsSlate = false;
	}
	PRIVATE_GAllowCommandletRendering = false;
}
