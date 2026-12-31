#include "AssetMoverPortability.h"

#include "AssetMoverCore.h"
#include "Misc/Paths.h"

namespace AssetMover::Portability
{
	namespace
	{
		constexpr int32 MaxNameBytes = 255;
		/** How many examples a length or collision finding names. */
		constexpr int32 MaxExamples = 3;

		TArray<FString> SplitSegments(const FString& Path)
		{
			TArray<FString> Segments;
			Path.ParseIntoArray(Segments, TEXT("/"), true);
			return Segments;
		}

		FString JoinSegments(const TArray<FString>& Segments, int32 Count)
		{
			FString Out;
			for (int32 Index = 0; Index < Count && Index < Segments.Num(); ++Index)
			{
				Out += (Index > 0 ? TEXT("/") : TEXT("")) + Segments[Index];
			}
			return Out;
		}

		void AddFinding(FResult& InOut, const FString& Path, const FString& Message, bool bBlocking)
		{
			FFinding& Finding = InOut.Findings.AddDefaulted_GetRef();
			Finding.Path = Path;
			Finding.Message = Message;
			Finding.bBlocking = bBlocking;
		}

		/** Longest of Paths, and how many are over the budget. */
		void MeasurePaths(const TArray<FString>& FullPaths, const FBudget& Budget, int32& OutOver, FString& OutLongest, int32& OutLongestLength, TArray<FString>& OutExamples)
		{
			OutOver = 0;
			OutLongestLength = 0;
			for (const FString& FullPath : FullPaths)
			{
				if (FullPath.Len() > OutLongestLength)
				{
					OutLongestLength = FullPath.Len();
					OutLongest = FullPath;
				}
				if (IsOverBudget(FullPath, Budget))
				{
					++OutOver;
					if (OutExamples.Num() < MaxExamples)
					{
						OutExamples.Add(FullPath);
					}
				}
			}
		}

		void ReportLengths(const FString& Kind, const TArray<FString>& FullPaths, const FBudget& Budget, FResult& InOut)
		{
			int32 Over = 0;
			int32 LongestLength = 0;
			FString Longest;
			TArray<FString> Examples;
			MeasurePaths(FullPaths, Budget, Over, Longest, LongestLength, Examples);
			if (Over == 0)
			{
				return;
			}
			AddFinding(InOut, Examples[0],
				FString::Printf(TEXT("%d %s path%s over the %d character budget (longest %d characters).%s"), Over, *Kind, Over == 1 ? TEXT("") : TEXT("s"),
					Budget.MaxPathLength, LongestLength, Budget.bStrict ? TEXT("") : TEXT(" Shorten the destination or the backup folder, or raise the budget.")),
				Budget.bStrict);
		}
	}

	FRules ResolveRules(EAssetMoverPortabilityTarget Target)
	{
		FRules Rules;
		switch (Target)
		{
		case EAssetMoverPortabilityTarget::Win64:
			Rules.bWindows = true;
			break;
		case EAssetMoverPortabilityTarget::Linux:
			Rules.bLinux = true;
			break;
		case EAssetMoverPortabilityTarget::Both:
			Rules.bWindows = true;
			Rules.bLinux = true;
			break;
		case EAssetMoverPortabilityTarget::Native:
		default:
#if PLATFORM_WINDOWS
			Rules.bWindows = true;
#else
			Rules.bLinux = true;
#endif
			break;
		}
		return Rules;
	}

	FString ToString(EAssetMoverPortabilityTarget Target)
	{
		switch (Target)
		{
		case EAssetMoverPortabilityTarget::Win64: return TEXT("win64");
		case EAssetMoverPortabilityTarget::Linux: return TEXT("linux");
		case EAssetMoverPortabilityTarget::Both: return TEXT("both");
		case EAssetMoverPortabilityTarget::Native:
		default: return TEXT("native");
		}
	}

	bool TryParseTarget(const FString& Text, EAssetMoverPortabilityTarget& OutTarget)
	{
		const FString Trimmed = Text.TrimStartAndEnd().TrimQuotes();
		for (const EAssetMoverPortabilityTarget Candidate : { EAssetMoverPortabilityTarget::Native, EAssetMoverPortabilityTarget::Win64,
			EAssetMoverPortabilityTarget::Linux, EAssetMoverPortabilityTarget::Both })
		{
			if (Trimmed.Equals(ToString(Candidate), ESearchCase::IgnoreCase))
			{
				OutTarget = Candidate;
				return true;
			}
		}
		return false;
	}

	bool FResult::HasBlocking() const
	{
		return Findings.ContainsByPredicate([](const FFinding& Finding) { return Finding.bBlocking; });
	}

	TArray<FString> FResult::Describe(bool bBlockingOnly) const
	{
		TArray<FString> Lines;
		for (const FFinding& Finding : Findings)
		{
			if (!bBlockingOnly || Finding.bBlocking)
			{
				Lines.Add(Finding.Path.IsEmpty() ? Finding.Message : FString::Printf(TEXT("%s: %s"), *Finding.Path, *Finding.Message));
			}
		}
		return Lines;
	}

	bool IsWindowsReservedName(const FString& Segment)
	{
		// Windows ignores everything after the first period when it decides a name is a device: "CON.txt" is still CON.
		int32 Period = INDEX_NONE;
		FString Stem = Segment;
		if (Segment.FindChar(TEXT('.'), Period))
		{
			Stem = Segment.Left(Period);
		}
		// "CON " with trailing spaces is the device too.
		Stem = Stem.TrimEnd().ToUpper();
		if (Stem == TEXT("CON") || Stem == TEXT("PRN") || Stem == TEXT("AUX") || Stem == TEXT("NUL"))
		{
			return true;
		}
		if (Stem.Len() == 4 && (Stem.StartsWith(TEXT("COM")) || Stem.StartsWith(TEXT("LPT"))) && Stem[3] >= TEXT('1') && Stem[3] <= TEXT('9'))
		{
			return true;
		}
		return false;
	}

	bool FindWindowsInvalidChar(const FString& Segment, TCHAR& OutChar)
	{
		for (const TCHAR Char : Segment)
		{
			if (Char < 32 || Char == TEXT('<') || Char == TEXT('>') || Char == TEXT(':') || Char == TEXT('"') || Char == TEXT('|')
				|| Char == TEXT('?') || Char == TEXT('*') || Char == TEXT('\\'))
			{
				OutChar = Char;
				return true;
			}
		}
		return false;
	}

	bool HasTrailingSpaceOrPeriod(const FString& Segment)
	{
		if (Segment.IsEmpty() || Segment == TEXT(".") || Segment == TEXT(".."))
		{
			return false;
		}
		const TCHAR Last = Segment[Segment.Len() - 1];
		return Last == TEXT(' ') || Last == TEXT('.');
	}

	void CheckPathSegments(const FString& Path, const FRules& Rules, FResult& InOut)
	{
		const TArray<FString> Segments = SplitSegments(Path);
		for (int32 Index = 0; Index < Segments.Num(); ++Index)
		{
			const FString& Segment = Segments[Index];
			const FString Where = JoinSegments(Segments, Index + 1);
			if (Rules.bWindows)
			{
				TCHAR Invalid = 0;
				if (IsWindowsReservedName(Segment))
				{
					AddFinding(InOut, Where, FString::Printf(TEXT("\"%s\" is a reserved device name on Windows, so this file or folder cannot be created there."), *Segment), true);
				}
				else if (FindWindowsInvalidChar(Segment, Invalid))
				{
					AddFinding(InOut, Where, Invalid < 32
						? FString::Printf(TEXT("\"%s\" has a control character (code %d) that Windows file names cannot hold."), *Segment, static_cast<int32>(Invalid))
						: FString::Printf(TEXT("\"%s\" has the character '%c', which Windows file names cannot hold."), *Segment, Invalid), true);
				}
				else if (HasTrailingSpaceOrPeriod(Segment))
				{
					AddFinding(InOut, Where, FString::Printf(TEXT("\"%s\" ends in a space or a period, which Windows removes, so the name would change."), *Segment), true);
				}
			}
			if (Rules.bLinux || Rules.bWindows)
			{
				// Both file systems cap a single name at 255 (bytes on Linux, UTF-16 units on Windows).
				const FTCHARToUTF8 Utf8(*Segment);
				const int32 Size = Rules.bLinux ? Utf8.Length() : Segment.Len();
				if (Size > MaxNameBytes)
				{
					AddFinding(InOut, Where, FString::Printf(TEXT("A single file or folder name is %d %s long; the limit is %d."), Size, Rules.bLinux ? TEXT("bytes") : TEXT("characters"), MaxNameBytes), true);
				}
			}
		}
	}

	void FindCaseCollisions(const FString& Label, const TArray<FString>& RelativePaths, const FRules& Rules, FResult& InOut)
	{
		if (!Rules.bWindows)
		{
			return;
		}
		// Every folder prefix and every file, folded to lower case, with the distinct spellings seen for it.
		TMap<FString, TArray<FString>> Spellings;
		for (const FString& Path : RelativePaths)
		{
			const TArray<FString> Segments = SplitSegments(Path);
			for (int32 Count = 1; Count <= Segments.Num(); ++Count)
			{
				const FString Exact = JoinSegments(Segments, Count);
				TArray<FString>& Seen = Spellings.FindOrAdd(Exact.ToLower());
				// FString's == ignores case, so the spellings are compared exactly here.
				if (!Seen.ContainsByPredicate([&Exact](const FString& Known) { return Known.Equals(Exact, ESearchCase::CaseSensitive); }))
				{
					Seen.Add(Exact);
				}
			}
		}
		TSet<FString> Collisions;
		for (const TPair<FString, TArray<FString>>& Pair : Spellings)
		{
			if (Pair.Value.Num() > 1)
			{
				Collisions.Add(Pair.Key);
			}
		}
		TArray<FString> Ordered = Collisions.Array();
		Ordered.Sort();
		for (const FString& Key : Ordered)
		{
			// A colliding parent folder already explains everything below it.
			const int32 Slash = Key.Find(TEXT("/"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			if (Slash != INDEX_NONE && Collisions.Contains(Key.Left(Slash)))
			{
				continue;
			}
			TArray<FString> Names = Spellings[Key];
			Names.Sort();
			AddFinding(InOut, Names[0], FString::Printf(TEXT("In %s, %s differ only in letter case, so only one of them can exist on Windows."), *Label,
				*FString::Join(Names, TEXT(" and "))), true);
		}
	}

	bool IsOverBudget(const FString& FullPath, const FBudget& Budget)
	{
		return FullPath.Len() > Budget.MaxPathLength;
	}

	FString GetSnapshotFolderName(const FString& MapRelativePathWithoutExtension)
	{
		return MapRelativePathWithoutExtension.Replace(TEXT("/"), TEXT("~"));
	}

	FResult Analyze(const FInputs& Inputs, EAssetMoverPortabilityTarget Target, const FBudget& Budget)
	{
		FResult Result;
		const FRules Rules = ResolveRules(Target);

		// The destination's own folders: package names are already valid, but a folder named CON is not a valid Windows folder.
		if (Inputs.DestinationContentPath.Len() > 1)
		{
			const int32 SecondSlash = Inputs.DestinationContentPath.Find(TEXT("/"), ESearchCase::CaseSensitive, ESearchDir::FromStart, 1);
			if (SecondSlash != INDEX_NONE)
			{
				CheckPathSegments(Inputs.DestinationContentPath.Mid(SecondSlash + 1), Rules, Result);
			}
		}

		TArray<FString> DestinationPaths;
		TArray<FString> BackupPaths;
		TArray<FString> StagingPaths;
		TArray<FString> SnapshotPaths;
		TArray<FString> RollbackPaths;

		// Maps first, longest first, so an actor file is matched to the map whose folder it sits in.
		TArray<FString> MapRelatives;
		for (const FPathGroup& Group : Inputs.Groups)
		{
			if (Group.BackupSubdir == TEXT("Source"))
			{
				for (const FString& Path : Group.RelativePaths)
				{
					if (Path.EndsWith(TEXT(".umap"), ESearchCase::IgnoreCase))
					{
						MapRelatives.Add(Path.LeftChop(5));
					}
				}
			}
		}
		MapRelatives.Sort([](const FString& A, const FString& B) { return A.Len() > B.Len(); });

		for (const FPathGroup& Group : Inputs.Groups)
		{
			FResult GroupResult;
			for (const FString& Path : Group.RelativePaths)
			{
				CheckPathSegments(Path, Rules, GroupResult);
			}
			// A long run of identical findings (every file in a folder named "CON") is one finding for the folder.
			FExactStringSet Seen;
			for (const FFinding& Finding : GroupResult.Findings)
			{
				if (!Seen.Contains(Finding.Path + Finding.Message))
				{
					Seen.Add(Finding.Path + Finding.Message);
					AddFinding(Result, FString::Printf(TEXT("%s/%s"), *Group.Label, *Finding.Path), Finding.Message, Finding.bBlocking);
				}
			}
			FindCaseCollisions(Group.Label, Group.RelativePaths, Rules, Result);

			for (const FString& Path : Group.RelativePaths)
			{
				DestinationPaths.Add(Group.DestinationRoot / Path);
				// The copy a cross-volume move stages beside the destination (.assetmover-copy) and the folder a rollback stages
				// beside the live one (.assetmover-restore-<12 characters>) are the longest generated names there.
				StagingPaths.Add(Group.DestinationRoot + TEXT(".assetmover-restore-xxxxxxxxxxxx") / Path);
				if (!Inputs.BackupRoot.IsEmpty())
				{
					BackupPaths.Add(Inputs.BackupRoot / Group.BackupSubdir / Path);
					if (Inputs.bReplace)
					{
						// The old destination is backed up under Replaced/, and parked there again by a rollback.
						BackupPaths.Add(Inputs.BackupRoot / TEXT("Replaced") / (Group.BackupSubdir == TEXT("Source") ? FString(TEXT("Content")) : Group.BackupSubdir) / Path);
					}
				}
				if (!Inputs.JobDir.IsEmpty())
				{
					RollbackPaths.Add(Inputs.JobDir / TEXT("rollback/Previous") / (Group.BackupSubdir == TEXT("Source") ? FString(TEXT("Replaced/Content")) : FString(TEXT("Replaced")) / Group.BackupSubdir) / Path);
				}
			}

			// Snapshots hold one map's files and its actor and object folders, in a flat folder named after the map.
			if (!Inputs.JobDir.IsEmpty())
			{
				const FString SnapshotsRoot = Inputs.JobDir / TEXT("snapshots");
				for (const FString& Path : Group.RelativePaths)
				{
					if (Group.BackupSubdir == TEXT("Source"))
					{
						if (Path.EndsWith(TEXT(".umap"), ESearchCase::IgnoreCase))
						{
							const FString MapRelative = Path.LeftChop(5);
							SnapshotPaths.Add(SnapshotsRoot / GetSnapshotFolderName(MapRelative) / TEXT("MapFiles") / FPaths::GetCleanFilename(Path));
						}
						continue;
					}
					for (const FString& MapRelative : MapRelatives)
					{
						if (Path.StartsWith(MapRelative + TEXT("/"), ESearchCase::IgnoreCase))
						{
							SnapshotPaths.Add(SnapshotsRoot / GetSnapshotFolderName(MapRelative) / Group.BackupSubdir / Path.Mid(MapRelative.Len() + 1));
							break;
						}
					}
				}
			}
		}

		ReportLengths(TEXT("destination"), DestinationPaths, Budget, Result);
		ReportLengths(TEXT("backup"), BackupPaths, Budget, Result);
		ReportLengths(TEXT("staging"), StagingPaths, Budget, Result);
		ReportLengths(TEXT("snapshot"), SnapshotPaths, Budget, Result);
		ReportLengths(TEXT("rollback"), RollbackPaths, Budget, Result);
		return Result;
	}
}
