#include "AssetMoverCore.h"

#include "AssetMoverLog.h"
#include "AssetMoverSettings.h"
#include "AssetMoverTypes.h"
#include "Engine/Level.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"
#include "UObject/CoreRedirects.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"

#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#include "Windows/AllowWindowsPlatformTypes.h"
#include <shellapi.h>
#include "Windows/HideWindowsPlatformTypes.h"
#ifndef IO_REPARSE_TAG_MOUNT_POINT
#define IO_REPARSE_TAG_MOUNT_POINT (0xA0000003L)
#endif
#ifndef IO_REPARSE_TAG_SYMLINK
#define IO_REPARSE_TAG_SYMLINK (0xA000000CL)
#endif
// WSL-created symbolic links on NTFS.
#ifndef IO_REPARSE_TAG_LX_SYMLINK
#define IO_REPARSE_TAG_LX_SYMLINK (0xA000001DL)
#endif
#elif PLATFORM_UNIX || PLATFORM_MAC
#include <cerrno>
#include <climits>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if PLATFORM_LINUX || PLATFORM_MAC
#include <cstdlib>
#endif

#if PLATFORM_MAC
#include <sys/sysctl.h>
#endif

namespace AssetMover
{
	namespace
	{
		const TCHAR* ExternalActorsFolder = TEXT("__ExternalActors__");
		const TCHAR* ExternalObjectsFolder = TEXT("__ExternalObjects__");

#if PLATFORM_WINDOWS
		FString MakeWinLongPath(const FString& InPath)
		{
			FString Path = InPath;
			FPaths::MakePlatformFilename(Path);
			if (!Path.StartsWith(TEXT("\\\\?\\")))
			{
				Path = CollapseDuplicateBackslashes(Path);
			}
			if (Path.Len() == 2 && Path[1] == TEXT(':'))
			{
				Path += TEXT("\\");
			}
			while (Path.Len() > 3 && Path.EndsWith(TEXT("\\")))
			{
				Path.LeftChopInline(1);
			}
			if (Path.StartsWith(TEXT("\\\\?\\")))
			{
				return Path;
			}
			return Path.StartsWith(TEXT("\\\\")) ? TEXT("\\\\?\\UNC\\") + Path.Mid(2) : TEXT("\\\\?\\") + Path;
		}

		bool IsLinkOrJunctionReparseTag(DWORD ReparseTag)
		{
			return ReparseTag == IO_REPARSE_TAG_SYMLINK || ReparseTag == IO_REPARSE_TAG_MOUNT_POINT || ReparseTag == IO_REPARSE_TAG_LX_SYMLINK;
		}

		bool IsWinReparseLinkOrJunction(const FString& WinPath, DWORD Attrs)
		{
			if (Attrs == INVALID_FILE_ATTRIBUTES || (Attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
			{
				return false;
			}
			WIN32_FIND_DATAW FindData;
			const HANDLE FindHandle = FindFirstFileW(*WinPath, &FindData);
			if (FindHandle == INVALID_HANDLE_VALUE)
			{
				return true;
			}
			FindClose(FindHandle);
			return FindData.dwReserved0 == 0 || IsLinkOrJunctionReparseTag(FindData.dwReserved0);
		}
#endif

		bool IsPathSymlinkOrReparsePoint(const FString& Path)
		{
			if (Path.IsEmpty())
			{
				return false;
			}
#if PLATFORM_WINDOWS
			FString Clean = FPaths::ConvertRelativePathToFull(Path);
			FPaths::NormalizeDirectoryName(Clean);
			const FString WinPath = MakeWinLongPath(Clean);
			const DWORD Attrs = GetFileAttributesW(*WinPath);
			return IsWinReparseLinkOrJunction(WinPath, Attrs);
#elif PLATFORM_UNIX || PLATFORM_MAC
			FString Clean = Path;
			FPaths::NormalizeDirectoryName(Clean);
			while (Clean.Len() > 1 && Clean.EndsWith(TEXT("/")))
			{
				Clean.LeftChopInline(1);
			}
			struct stat Stat;
			return lstat(TCHAR_TO_UTF8(*Clean), &Stat) == 0 && S_ISLNK(Stat.st_mode);
#else
			return false;
#endif
		}

		FString DirectoryMoveMarker(const FString& To)
		{
			return To + TEXT(".assetmover-publish");
		}

		bool RenameDirectory(const FString& From, const FString& To)
		{
#if PLATFORM_UNIX || PLATFORM_MAC
			// The Unix MoveFile API attempts a file copy on EXDEV. That can leave a regular file at To.
			return std::rename(TCHAR_TO_UTF8(*From), TCHAR_TO_UTF8(*To)) == 0;
#else
			return FPlatformFileManager::Get().GetPlatformFile().MoveFile(*To, *From);
#endif
		}

		FString ExternalPath(const FString& ContentPath, const TCHAR* FolderName)
		{
			FString Mount;
			FString Relative;
			if (!SplitMount(ContentPath, Mount, Relative))
			{
				return FString();
			}
			return Relative.IsEmpty()
				? Mount + FolderName
				: Mount + FolderName + TEXT("/") + Relative;
		}

		/** True when Trimmed (after stripping any // comment) is a [CoreRedirects] section header. */
		bool IsCoreRedirectsSectionHeader(const FString& Trimmed)
		{
			const int32 Slash = Trimmed.Find(TEXT("//"));
			const FString Header = (Slash == INDEX_NONE ? Trimmed : Trimmed.Left(Slash)).TrimEnd();
			return Header.StartsWith(TEXT("[")) && Header.Equals(TEXT("[CoreRedirects]"), ESearchCase::IgnoreCase);
		}

		/** Strips trailing // comments outside double quotes, matching UE ConfigCacheIni SwallowDoubleSlashComments. */
		FString StripIniDoubleSlashComment(const FString& Line)
		{
			bool bInQuotes = false;
			for (int32 Index = 0; Index + 1 < Line.Len(); ++Index)
			{
				const TCHAR Ch = Line[Index];
				if (Ch == TEXT('"'))
				{
					bInQuotes = !bInQuotes;
				}
				else if (!bInQuotes && Ch == TEXT('/') && Line[Index + 1] == TEXT('/'))
				{
					return Line.Left(Index).TrimEnd();
				}
			}
			return Line;
		}

		/** Extracts the prefix (+, -, !, ^, ., or 0) and trimmed value when the key matches PackageRedirects. */
		bool ParsePackageRedirectLine(const FString& TrimmedIn, TCHAR& OutPrefix, FString* OutValue = nullptr)
		{
			OutPrefix = TEXT('\0');
			if (OutValue)
			{
				OutValue->Reset();
			}
			const FString Trimmed = StripIniDoubleSlashComment(TrimmedIn);
			if (Trimmed.IsEmpty() || Trimmed.StartsWith(TEXT(";")) || Trimmed.StartsWith(TEXT("[")))
			{
				return false;
			}
			const int32 Eq = Trimmed.Find(TEXT("="));
			if (Eq == INDEX_NONE)
			{
				return false;
			}
			FString Key = Trimmed.Left(Eq).TrimStartAndEnd();
			// FConfigFile::ProcessInputFileContents skips a leading '~' (a packaging marker) before it reads the command character, so
			// "~!PackageRedirects=ClearArray" clears the array like "!PackageRedirects=ClearArray".
			if (Key.StartsWith(TEXT("~")))
			{
				Key.RightChopInline(1);
				Key.TrimStartInline();
			}
			if (!Key.IsEmpty() && (Key[0] == TEXT('+') || Key[0] == TEXT('-') || Key[0] == TEXT('!') || Key[0] == TEXT('^') || Key[0] == TEXT('.')))
			{
				OutPrefix = Key[0];
				Key.RightChopInline(1);
				Key.TrimStartAndEndInline();
			}
			if (!Key.Equals(TEXT("PackageRedirects"), ESearchCase::IgnoreCase))
			{
				return false;
			}
			if (OutValue)
			{
				*OutValue = Trimmed.Mid(Eq + 1).TrimStartAndEnd();
			}
			return true;
		}

		/**
		 * True when UE parses the boolean redirect option Key (for example "MatchWildcard") as true. CoreRedirects reads these with
		 * FParse::Bool, so this calls it: the key must follow a non-alphanumeric character outside any quoted string, a quote touching
		 * the '=' wraps the value, otherwise leading whitespace is skipped and the value ends at a comma, parenthesis or whitespace,
		 * then FCString::ToBool decides. So MatchWildcard="true" and MatchWildcard= true work, but MatchWildcard= "1" reads the token
		 * "1" with its quotes and is false.
		 */
		bool IsRedirectOptionTrue(const FString& Value, const TCHAR* Key)
		{
			bool bOn = false;
			const FString Match = FString(Key) + TEXT("=");
			return FParse::Bool(*Value, *Match, bOn) && bOn;
		}

		bool IsMatchWildcardTrue(const FString& Value)
		{
			return IsRedirectOptionTrue(Value, TEXT("MatchWildcard"));
		}

		/**
		 * Reads Key from a redirect value exactly as UE's ReadRedirectsFromIni does: FParse::Value(Value, "Key=", Out) with
		 * stop-on-separator. A quote right after the '=' wraps the value up to the next quote (no escapes); otherwise leading
		 * whitespace is skipped and the token ends at a comma, parenthesis or whitespace, keeping any quote characters in it. So
		 * OldName= "/Game/Pack/..." reads as "/Game/Pack/..." WITH its quotes, which UE rejects as a wildcard redirect.
		 */
		FString ReadRedirectField(const FString& Value, const TCHAR* Key)
		{
			FString Out;
			const FString Match = FString(Key) + TEXT("=");
			if (!FParse::Value(*Value, *Match, Out))
			{
				return FString();
			}
			return Out;
		}

		/**
		 * Reads Key="Value" or unquoted Key=Value from a redirect line, forgiving spaces and quotes after the '='. Only for
		 * conservative checks (conflicts, removals, edits since a job) where reading a line the way its author meant it is the safe
		 * side; whether a line is a working redirect must use ReadRedirectField, which reads it the way UE does.
		 */
		FString ReadRedirectFieldLoose(const FString& Line, const TCHAR* Key)
		{
			const FString Marker = FString(Key) + TEXT("=");
			const int32 Start = Line.Find(Marker, ESearchCase::IgnoreCase);
			if (Start == INDEX_NONE)
			{
				return FString();
			}
			int32 ValueStart = Start + Marker.Len();
			while (ValueStart < Line.Len() && FChar::IsWhitespace(Line[ValueStart]))
			{
				++ValueStart;
			}
			if (ValueStart >= Line.Len())
			{
				return FString();
			}
			if (Line[ValueStart] == TEXT('"'))
			{
				++ValueStart;
				const int32 End = Line.Find(TEXT("\""), ESearchCase::CaseSensitive, ESearchDir::FromStart, ValueStart);
				return End == INDEX_NONE ? FString() : Line.Mid(ValueStart, End - ValueStart);
			}
			int32 End = ValueStart;
			while (End < Line.Len() && Line[End] != TEXT(',') && Line[End] != TEXT(')') && !FChar::IsWhitespace(Line[End]))
			{
				++End;
			}
			return Line.Mid(ValueStart, End - ValueStart);
		}

		bool IsMapPackageOnDisk(const FString& LongPackageName)
		{
			if (!FPackageName::IsValidLongPackageName(LongPackageName))
			{
				return false;
			}
			FString Filename;
			return FPackageName::DoesPackageExist(LongPackageName, &Filename)
				&& Filename.EndsWith(FPackageName::GetMapPackageExtension(), ESearchCase::IgnoreCase);
		}

		int32 CountBytes(const TArray<uint8>& Haystack, const TArray<uint8>& Needle, bool bFirstOnly = false)
		{
			if (Needle.Num() == 0 || Haystack.Num() < Needle.Num())
			{
				return 0;
			}
			int32 Count = 0;
			const uint8 First = Needle[0];
			const int32 Last = Haystack.Num() - Needle.Num();
			for (int32 Index = 0; Index <= Last; ++Index)
			{
				if (Haystack[Index] == First && FMemory::Memcmp(&Haystack[Index], Needle.GetData(), Needle.Num()) == 0)
				{
					if (bFirstOnly)
					{
						return 1;
					}
					++Count;
					Index += Needle.Num() - 1;
				}
			}
			return Count;
		}
	}

	namespace
	{
		TArray<FString> ReadEngineParsedValues(const FString& IniText, const TCHAR* Key)
		{
			FConfigFile Parsed;
			Parsed.CombineFromBuffer(IniText, TEXT("AssetMoverRedirectCheck.ini"));
			TArray<FString> Values;
			if (const FConfigSection* Section = Parsed.FindSection(TEXT("CoreRedirects")))
			{
				const FName KeyName(Key);
				for (auto It = Section->CreateConstKeyIterator(KeyName); It; ++It)
				{
					Values.Add(It.Value().GetSavedValue());
				}
			}
			return Values;
		}
	}

	TArray<FString> ReadPackageRedirectValues(const FString& IniText)
	{
		return ReadEngineParsedValues(IniText, TEXT("PackageRedirects"));
	}

	TArray<FString> ReadPackageRedirectRemovals(const FString& IniText)
	{
		// Turn each removal line into a line that keeps its value under a key of its own and let Unreal's parser read the file, so the
		// values are exactly what a removal compares. Every section is rewritten: only the parser decides which one is [CoreRedirects].
		static const TCHAR* RemovalKey = TEXT("AssetMoverRemovedPackageRedirects");
		TArray<FString> Lines;
		IniText.ParseIntoArray(Lines, TEXT("\n"), false);
		bool bAnyRemoval = false;
		for (FString& Line : Lines)
		{
			TCHAR Prefix = TEXT('\0');
			int32 Eq = INDEX_NONE;
			if (ParsePackageRedirectLine(Line.TrimStartAndEnd(), Prefix) && Prefix == TEXT('-') && Line.FindChar(TEXT('='), Eq))
			{
				Line = FString(TEXT(".")) + RemovalKey + Line.Mid(Eq);
				bAnyRemoval = true;
			}
		}
		return bAnyRemoval ? ReadEngineParsedValues(FString::Join(Lines, TEXT("\n")), RemovalKey) : TArray<FString>();
	}

	FString NormalizeContentPath(const FString& InPath)
	{
		FString Path = InPath.TrimStartAndEnd();
		Path.ReplaceInline(TEXT("\\"), TEXT("/"));
		while (Path.Len() > 1 && Path.EndsWith(TEXT("/")))
		{
			Path.LeftChopInline(1);
		}
		if (!Path.IsEmpty() && !Path.StartsWith(TEXT("/")))
		{
			Path = TEXT("/") + Path;
		}
		return Path;
	}

	bool SplitMount(const FString& ContentPath, FString& OutMount, FString& OutRelative)
	{
		const FString Path = NormalizeContentPath(ContentPath);
		if (Path.Len() < 2)
		{
			return false;
		}
		const int32 SecondSlash = Path.Find(TEXT("/"), ESearchCase::CaseSensitive, ESearchDir::FromStart, 1);
		if (SecondSlash == INDEX_NONE)
		{
			OutMount = Path + TEXT("/");
			OutRelative.Reset();
			return true;
		}
		OutMount = Path.Left(SecondSlash + 1);
		OutRelative = Path.Mid(SecondSlash + 1);
		return true;
	}

	bool ValidateMove(const FString& SourceIn, const FString& DestinationIn, FString& OutError)
	{
		const FString Source = NormalizeContentPath(SourceIn);
		const FString Destination = NormalizeContentPath(DestinationIn);

		for (const FString& Path : { Source, Destination })
		{
			FText Reason;
			if (!FPackageName::IsValidLongPackageName(Path, false, &Reason))
			{
				OutError = FString::Printf(TEXT("%s is not a writable content path: %s"), *Path, *Reason.ToString());
				return false;
			}
			if (Path.Contains(TEXT("__External")))
			{
				OutError = FString::Printf(TEXT("%s is inside an actor or object file folder. Move the folder that holds the maps instead."), *Path);
				return false;
			}
			// Engine and engine-plugin content is shared by every project, but the redirect would only go into this one.
			FString Directory;
			const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
			if (!ContentPathToDirectory(Path, Directory) || !FPaths::IsUnderDirectory(Directory, ProjectDir))
			{
				OutError = FString::Printf(TEXT("%s is not this project's content (for example engine content). Asset Mover only moves content stored in the project."), *Path);
				return false;
			}
		}

		FString SourceMount, SourceRelative, DestinationMount, DestinationRelative;
		SplitMount(Source, SourceMount, SourceRelative);
		SplitMount(Destination, DestinationMount, DestinationRelative);
		if (SourceRelative.IsEmpty() || DestinationRelative.IsEmpty())
		{
			OutError = TEXT("Neither path can be a content root such as /Game. Pick a folder inside it.");
			return false;
		}
		if (!SourceMount.Equals(DestinationMount, ESearchCase::IgnoreCase))
		{
			OutError = FString::Printf(TEXT("Source and destination must share a content root (%s vs %s)."), *SourceMount, *DestinationMount);
			return false;
		}
		if (Source.Equals(Destination, ESearchCase::IgnoreCase))
		{
			OutError = TEXT("Source and destination are the same folder.");
			return false;
		}
		if (IsUnderContentPath(Destination, Source))
		{
			OutError = TEXT("The destination is inside the source folder.");
			return false;
		}
		if (IsUnderContentPath(Source, Destination))
		{
			OutError = TEXT("The source is inside the destination folder.");
			return false;
		}
		return true;
	}

	FString GetExternalActorsPath(const FString& ContentPath)
	{
		return ExternalPath(ContentPath, ExternalActorsFolder);
	}

	FString GetExternalObjectsPath(const FString& ContentPath)
	{
		return ExternalPath(ContentPath, ExternalObjectsFolder);
	}

	bool ContentPathToDirectory(const FString& ContentPath, FString& OutDirectory)
	{
		FString Filename;
		if (!FPackageName::TryConvertLongPackageNameToFilename(NormalizeContentPath(ContentPath), Filename))
		{
			return false;
		}
		OutDirectory = FPaths::ConvertRelativePathToFull(Filename);
		FPaths::NormalizeDirectoryName(OutDirectory);
		return true;
	}

	FString CanonicalProjectPath(FString Path)
	{
		Path = FPaths::ConvertRelativePathToFull(Path);
#if PLATFORM_WINDOWS
		FString Probe = Path;
		FPaths::NormalizeDirectoryName(Probe);
		FString Tail;
		while (!Probe.IsEmpty())
		{
			const FString WinProbe = MakeWinLongPath(Probe);
			const HANDLE Handle = CreateFileW(
				*WinProbe,
				0,
				FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr,
				OPEN_EXISTING,
				FILE_FLAG_BACKUP_SEMANTICS,
				nullptr);
			if (Handle != INVALID_HANDLE_VALUE)
			{
				WCHAR Buffer[MAX_PATH];
				const DWORD Len = GetFinalPathNameByHandleW(Handle, Buffer, UE_ARRAY_COUNT(Buffer), FILE_NAME_NORMALIZED);
				FString Resolved;
				if (Len > 0 && Len < UE_ARRAY_COUNT(Buffer))
				{
					Resolved = Buffer;
				}
				else if (Len >= UE_ARRAY_COUNT(Buffer))
				{
					TArray<WCHAR> LargeBuffer;
					LargeBuffer.SetNumZeroed(static_cast<int32>(Len) + 1);
					const DWORD RetryLen = GetFinalPathNameByHandleW(Handle, LargeBuffer.GetData(), static_cast<DWORD>(LargeBuffer.Num()), FILE_NAME_NORMALIZED);
					if (RetryLen > 0 && RetryLen < static_cast<DWORD>(LargeBuffer.Num()))
					{
						Resolved = LargeBuffer.GetData();
					}
				}
				CloseHandle(Handle);
				if (!Resolved.IsEmpty())
				{
					if (Resolved.StartsWith(TEXT("\\\\?\\UNC\\"), ESearchCase::IgnoreCase))
					{
						Resolved = TEXT("\\\\") + Resolved.Mid(8);
					}
					else if (Resolved.StartsWith(TEXT("\\\\?\\")))
					{
						Resolved.RightChopInline(4);
					}
					FPaths::NormalizeDirectoryName(Resolved);
					Path = Tail.IsEmpty() ? Resolved : (Resolved / Tail);
					break;
				}
			}
			const FString Parent = FPaths::GetPath(Probe);
			if (Parent == Probe || Parent.IsEmpty())
			{
				break;
			}
			const FString Leaf = FPaths::GetCleanFilename(Probe);
			if (!Leaf.IsEmpty())
			{
				Tail = Tail.IsEmpty() ? Leaf : (Leaf / Tail);
			}
			Probe = Parent;
		}
#elif PLATFORM_LINUX || PLATFORM_MAC
		FString Probe = Path;
		FString Tail;
		while (!Probe.IsEmpty())
		{
			if (char* Resolved = realpath(TCHAR_TO_UTF8(*Probe), nullptr))
			{
				Path = UTF8_TO_TCHAR(Resolved);
				free(Resolved);
				if (!Tail.IsEmpty())
				{
					Path = Path / Tail;
				}
				break;
			}
			const FString Parent = FPaths::GetPath(Probe);
			if (Parent == Probe || Parent.IsEmpty())
			{
				break;
			}
			const FString Leaf = FPaths::GetCleanFilename(Probe);
			Tail = Tail.IsEmpty() ? Leaf : (Leaf / Tail);
			Probe = Parent;
		}
#endif
		Path = FPaths::ConvertRelativePathToFull(Path);
#if PLATFORM_WINDOWS
		Path.ToLowerInline();
#endif
		FPaths::NormalizeDirectoryName(Path);
		return Path;
	}

	bool IsDirectoryInsideMountContent(const FString& ContentPath, const FString& Directory, FString& OutError)
	{
		if (Directory.IsEmpty())
		{
			OutError = FString::Printf(TEXT("Content path %s mapped to an empty folder path."), *ContentPath);
			return false;
		}
		FString Mount;
		FString Relative;
		FString MountDir;
		if (!SplitMount(ContentPath, Mount, Relative) || !FPackageName::TryConvertLongPackageNameToFilename(Mount, MountDir))
		{
			OutError = FString::Printf(TEXT("Could not resolve the content root for %s."), *ContentPath);
			return false;
		}
		if (IsPathSymlinkOrReparsePoint(Directory))
		{
			OutError = FString::Printf(TEXT("%s is a symbolic link or reparse point. Asset Mover only operates on real folders inside the project's content root."), *Directory);
			return false;
		}
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		FString NormalizedMountDir = FPaths::ConvertRelativePathToFull(MountDir);
		FPaths::NormalizeDirectoryName(NormalizedMountDir);
		FString Probe = FPaths::ConvertRelativePathToFull(Directory);
		FPaths::NormalizeDirectoryName(Probe);
		while (!Probe.IsEmpty() && !Probe.Equals(NormalizedMountDir, Case))
		{
			if (IsPathSymlinkOrReparsePoint(Probe))
			{
				OutError = FString::Printf(TEXT("%s lies under symbolic link or reparse point %s. Asset Mover only operates on real folders inside the project's content root."), *Directory, *Probe);
				return false;
			}
			const FString Parent = FPaths::GetPath(Probe);
			if (Parent == Probe)
			{
				break;
			}
			Probe = Parent;
		}
		const FString CanonicalMount = CanonicalProjectPath(MountDir);
		const FString CanonicalDir = CanonicalProjectPath(Directory);
		if (CanonicalDir.Equals(CanonicalMount, Case) || !FPaths::IsUnderDirectory(CanonicalDir, CanonicalMount))
		{
			OutError = FString::Printf(TEXT("%s resolves to %s, outside the content root %s."), *Directory, *CanonicalDir, *CanonicalMount);
			return false;
		}
		return true;
	}

	bool IsUnderContentPath(const FString& PackageName, const FString& Root)
	{
		const FString NormalizedRoot = NormalizeContentPath(Root);
		return PackageName.Equals(NormalizedRoot, ESearchCase::IgnoreCase)
			|| PackageName.StartsWith(NormalizedRoot + TEXT("/"), ESearchCase::IgnoreCase);
	}

	FString RemapPackageName(const FString& PackageName, const FString& OldRoot, const FString& NewRoot)
	{
		const FString Old = NormalizeContentPath(OldRoot);
		if (!IsUnderContentPath(PackageName, Old))
		{
			return FString();
		}
		return NormalizeContentPath(NewRoot) + PackageName.Mid(Old.Len());
	}

	bool IsVfxClass(const FString& ClassName)
	{
		return ClassName.StartsWith(TEXT("Niagara")) || ClassName == TEXT("ParticleSystem");
	}

	int32 GetResavePriority(const FString& ClassName)
	{
		return (ClassName == TEXT("UserDefinedStruct") || ClassName == TEXT("UserDefinedEnum")) ? 0 : 1;
	}

	FString MakeRedirectLine(const FString& OldRoot, const FString& NewRoot)
	{
		return FString::Printf(TEXT("+PackageRedirects=(OldName=\"%s/...\",NewName=\"%s/\",MatchWildcard=true)"),
			*NormalizeContentPath(OldRoot), *NormalizeContentPath(NewRoot));
	}

	ERedirectEdit AddRedirectToIniText(const FString& InText, const FString& OldRootIn, const FString& NewRootIn, FString& OutText, FString& OutError)
	{
		const FString OldRoot = NormalizeContentPath(OldRootIn);
		const FString NewRoot = NormalizeContentPath(NewRootIn);
		const FString Eol = InText.Contains(TEXT("\r\n")) ? TEXT("\r\n") : TEXT("\n");

		TArray<FString> Lines;
		InText.ParseIntoArray(Lines, TEXT("\n"), false);
		for (FString& Line : Lines)
		{
			Line.RemoveFromEnd(TEXT("\r"));
		}

		struct FActiveRedirect
		{
			FString RawValue;
			FString OldNameRoot;
			FString NewName;
			bool bWildcard = false;
			bool bMaybeOverwrittenByBareSet = false;
			/** True when UE treats the trailing "..." as a wildcard: MatchWildcard parses as true. */
			bool bWorkingWildcard = false;
		};

		int32 SectionLine = INDEX_NONE;
		bool bInCoreRedirects = false;
		bool bClearedInThisFile = false;
		TArray<FActiveRedirect> ActiveRedirects;
		for (int32 Index = 0; Index < Lines.Num(); ++Index)
		{
			const FString Trimmed = Lines[Index].TrimStartAndEnd();
			if (Trimmed.StartsWith(TEXT("[")))
			{
				bInCoreRedirects = IsCoreRedirectsSectionHeader(Trimmed);
				if (bInCoreRedirects)
				{
					SectionLine = Index;
				}
				continue;
			}
			if (!bInCoreRedirects)
			{
				continue;
			}
			const FString Stripped = StripIniDoubleSlashComment(Trimmed);
			TCHAR Prefix = TEXT('\0');
			FString RawValue;
			if (!ParsePackageRedirectLine(Stripped, Prefix, &RawValue))
			{
				continue;
			}
			// Match Unreal's FConfigFile::ProcessCommand semantics:
			// '!' and '^' clear all entries; '-' removes ONE exact trimmed-value match; bare Set replaces slot 0
			// (definitely ActiveRedirects[0] after '!'/'^', or possibly BaseEngine.ini[0] otherwise).
			if (Prefix == TEXT('!') || Prefix == TEXT('^'))
			{
				bClearedInThisFile = true;
				ActiveRedirects.Reset();
				continue;
			}
			if (Prefix == TEXT('-'))
			{
				const int32 MatchIdx = ActiveRedirects.IndexOfByPredicate([&RawValue](const FActiveRedirect& Entry)
				{
					return Entry.RawValue.Equals(RawValue, ESearchCase::CaseSensitive);
				});
				if (MatchIdx != INDEX_NONE)
				{
					ActiveRedirects.RemoveAt(MatchIdx);
				}
				continue;
			}

			// Conflict checks read the line the way its author meant it (spaces and quotes forgiven) and count any trailing "..."
			// (conservative). Only a line UE itself reads as the same wildcard redirect can stand in for ours: its own FParse::Value
			// reading of OldName and NewName must match, MatchWildcard must parse as true, and no option may change what it does.
			const FString LooseOldName = ReadRedirectFieldLoose(Stripped, TEXT("OldName"));
			const FString LooseNewName = ReadRedirectFieldLoose(Stripped, TEXT("NewName"));
			const FString OldName = LooseOldName;
			const FString NewName = NormalizeContentPath(LooseNewName);
			const bool bWildcard = OldName.EndsWith(TEXT("..."));
			const bool bEngineReadsSameNames = ReadRedirectField(RawValue, TEXT("OldName")).Equals(LooseOldName, ESearchCase::CaseSensitive)
				&& ReadRedirectField(RawValue, TEXT("NewName")).Equals(LooseNewName, ESearchCase::CaseSensitive);
			const bool bChangedByOption = IsRedirectOptionTrue(RawValue, TEXT("Removed")) || IsRedirectOptionTrue(RawValue, TEXT("InstanceOnly"))
				|| IsRedirectOptionTrue(RawValue, TEXT("MatchSubstring"));
			// ReadRedirectsFromIni drops a redirect whose ValueChanges it cannot parse, and it looks for "ValueChanges=" as plain text
			// (any case, even inside a quoted name or after other letters), so any such text makes the line unreliable.
			const bool bHasValueChanges = RawValue.Contains(TEXT("ValueChanges="), ESearchCase::IgnoreCase);
			// UE replaces the matched prefix text as is, so only the exact names stand in for ours: "Game/Pack/...", "/Game/Pack//..."
			// or NewName="/Game/Moved" (no trailing slash) normalize to the same folders here but redirect elsewhere in UE.
			const bool bExactNames = LooseOldName.Equals(OldRoot + TEXT("/..."), ESearchCase::IgnoreCase)
				&& LooseNewName.Equals(NewRoot + TEXT("/"), ESearchCase::IgnoreCase);
			const bool bWorkingWildcard = bWildcard && bEngineReadsSameNames && bExactNames && !bChangedByOption && !bHasValueChanges
				&& IsMatchWildcardTrue(RawValue);
			const FString OldNameRoot = NormalizeContentPath(bWildcard ? OldName.LeftChop(3) : OldName);
			if (Prefix == TEXT('+'))
			{
				FActiveRedirect* Duplicate = ActiveRedirects.FindByPredicate([&RawValue](const FActiveRedirect& Entry)
				{
					return Entry.RawValue.Equals(RawValue, ESearchCase::CaseSensitive);
				});
				if (Duplicate)
				{
					Duplicate->bMaybeOverwrittenByBareSet = false;
					continue;
				}
			}

			FActiveRedirect NewEntry{ RawValue, OldNameRoot, NewName, bWildcard, false, bWorkingWildcard };
			if (Prefix == TEXT('\0'))
			{
				if (bClearedInThisFile && !ActiveRedirects.IsEmpty())
				{
					ActiveRedirects[0] = MoveTemp(NewEntry);
				}
				else if (!ActiveRedirects.IsEmpty())
				{
					ActiveRedirects[0].bMaybeOverwrittenByBareSet = true;
					ActiveRedirects.Add(MoveTemp(NewEntry));
				}
				else
				{
					ActiveRedirects.Add(MoveTemp(NewEntry));
				}
				continue;
			}

			ActiveRedirects.Add(MoveTemp(NewEntry));
		}

		bool bAlreadyPresent = false;
		for (const FActiveRedirect& Entry : ActiveRedirects)
		{
			if (Entry.OldNameRoot.IsEmpty())
			{
				continue;
			}
			if (Entry.bWildcard && Entry.OldNameRoot.Equals(OldRoot, ESearchCase::IgnoreCase))
			{
				if (Entry.NewName.Equals(NewRoot, ESearchCase::IgnoreCase))
				{
					if (!Entry.bMaybeOverwrittenByBareSet && Entry.bWorkingWildcard)
					{
						bAlreadyPresent = true;
					}
					continue;
				}
				OutError = FString::Printf(TEXT("%s already redirects to %s. Remove that redirect or move the pack there instead."), *OldRoot, *Entry.NewName);
				return ERedirectEdit::Conflict;
			}
			if (!Entry.NewName.IsEmpty() && (IsUnderContentPath(Entry.NewName, OldRoot) || (Entry.bWildcard && IsUnderContentPath(OldRoot, Entry.NewName))))
			{
				OutError = FString::Printf(TEXT("%s already redirects to %s. Unreal follows only one redirect, so moving %s would break references that still use %s. Update that redirect by hand first."),
					*Entry.OldNameRoot, *Entry.NewName, *OldRoot, *Entry.OldNameRoot);
				return ERedirectEdit::Conflict;
			}
			if (!Entry.bWildcard)
			{
				continue;
			}
			if (IsUnderContentPath(OldRoot, Entry.OldNameRoot) || IsUnderContentPath(Entry.OldNameRoot, OldRoot))
			{
				OutError = FString::Printf(TEXT("%s overlaps %s, which already redirects to %s. Update that redirect by hand first."),
					*OldRoot, *Entry.OldNameRoot, *Entry.NewName);
				return ERedirectEdit::Conflict;
			}
			if (IsUnderContentPath(NewRoot, Entry.OldNameRoot))
			{
				OutError = FString::Printf(TEXT("The destination %s is under %s, which is itself redirected to %s. Anything saved there would be unreachable."),
					*NewRoot, *Entry.OldNameRoot, *Entry.NewName);
				return ERedirectEdit::Conflict;
			}
		}
		if (bAlreadyPresent)
		{
			OutText = InText;
			return ERedirectEdit::AlreadyPresent;
		}

		const FString NewLine = MakeRedirectLine(OldRoot, NewRoot);
		if (SectionLine == INDEX_NONE)
		{
			// Drop trailing empty lines, then append a new section.
			while (Lines.Num() > 0 && Lines.Last().TrimStartAndEnd().IsEmpty())
			{
				Lines.Pop();
			}
			if (Lines.Num() > 0)
			{
				Lines.Add(FString());
			}
			Lines.Add(TEXT("[CoreRedirects]"));
			Lines.Add(NewLine);
			Lines.Add(FString());
		}
		else
		{
			int32 SectionEnd = Lines.Num();
			for (int32 Index = SectionLine + 1; Index < Lines.Num(); ++Index)
			{
				if (Lines[Index].TrimStartAndEnd().StartsWith(TEXT("[")))
				{
					SectionEnd = Index;
					break;
				}
			}
			int32 InsertAt = SectionEnd;
			while (InsertAt > SectionLine + 1 && Lines[InsertAt - 1].TrimStartAndEnd().IsEmpty())
			{
				--InsertAt;
			}
			Lines.Insert(NewLine, InsertAt);
		}

		OutText = FString::Join(Lines, *Eol);
		return ERedirectEdit::Added;
	}

	TArray<FRedirectPair> GetRedirectsForMove(const FString& Source, const FString& Destination)
	{
		return {
			{ NormalizeContentPath(Source), NormalizeContentPath(Destination) },
			{ GetExternalActorsPath(Source), GetExternalActorsPath(Destination) },
			{ GetExternalObjectsPath(Source), GetExternalObjectsPath(Destination) },
		};
	}

	bool AddRedirectsToIniFile(const FString& IniPath, const TArray<FRedirectPair>& Redirects, bool bWrite, const FString& BackupPath, int32& OutAdded, FString& OutError)
	{
		OutAdded = 0;

		TArray<uint8> Bytes;
		FString Text;
		FFileHelper::EEncodingOptions Encoding = FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM;
		const bool bExists = FPaths::FileExists(IniPath);
		if (bExists)
		{
			if (!FFileHelper::LoadFileToArray(Bytes, *IniPath, FILEREAD_Silent))
			{
				OutError = FString::Printf(TEXT("Could not read %s, so it was not changed."), *IniPath);
				return false;
			}
			if (Bytes.Num() >= 2 && Bytes[0] == 0xFF && Bytes[1] == 0xFE)
			{
				Encoding = FFileHelper::EEncodingOptions::ForceUnicode;
			}
			else if (Bytes.Num() >= 3 && Bytes[0] == 0xEF && Bytes[1] == 0xBB && Bytes[2] == 0xBF)
			{
				Encoding = FFileHelper::EEncodingOptions::ForceUTF8;
			}
			FFileHelper::BufferToString(Text, Bytes.GetData(), Bytes.Num());
		}

		FString Current = Text;
		for (const FRedirectPair& Redirect : Redirects)
		{
			FString Next;
			switch (AddRedirectToIniText(Current, Redirect.OldRoot, Redirect.NewRoot, Next, OutError))
			{
			case ERedirectEdit::Conflict:
				return false;
			case ERedirectEdit::AlreadyPresent:
				break;
			case ERedirectEdit::Added:
				Current = MoveTemp(Next);
				++OutAdded;
				break;
			}
		}
		if (!bWrite || OutAdded == 0)
		{
			return true;
		}

		if (!BackupPath.IsEmpty() && !FPaths::FileExists(BackupPath))
		{
			IFileManager::Get().MakeDirectory(*FPaths::GetPath(BackupPath), true);
			const FString TempBackup = BackupPath + TEXT(".copy");
			const bool bCopied = bExists
				? IFileManager::Get().Copy(*TempBackup, *IniPath, true, true) == COPY_OK && ReplaceFileAtomically(BackupPath, TempBackup)
				: WriteTextAtomically(BackupPath, FString());
			if (!bCopied)
			{
				OutError = FString::Printf(TEXT("Could not copy %s to %s before changing it."), *IniPath, *BackupPath);
				return false;
			}
		}

		// Write and check a temporary file first, so a failed write never leaves the real file truncated.
		const FString TempPath = IniPath + TEXT(".assetmover.tmp");
		FString Written;
		if (!FFileHelper::SaveStringToFile(Current, *TempPath, Encoding)
			|| !FFileHelper::LoadFileToString(Written, *TempPath)
			|| Written != Current)
		{
			IFileManager::Get().Delete(*TempPath, false, true, true);
			OutError = FString::Printf(TEXT("Could not write %s. Is the folder read-only?"), *TempPath);
			return false;
		}
		if (!ReplaceFileAtomically(IniPath, TempPath))
		{
			OutError = FString::Printf(TEXT("Could not replace %s with %s. The original is at %s."), *IniPath, *TempPath, BackupPath.IsEmpty() ? TEXT("(no copy)") : *BackupPath);
			return false;
		}
		return true;
	}

	bool RemoveOwnedRedirects(const FString& IniPath, const FString& BeforePath, TConstArrayView<FRedirectPair> Redirects,
		bool bWrite, FString& OutError, bool* OutHasChanges)
	{
		if (OutHasChanges)
		{
			*OutHasChanges = false;
		}
		FString Before;
		if (!FFileHelper::LoadFileToString(Before, *BeforePath))
		{
			OutError = FString::Printf(TEXT("Could not read the original redirect configuration at %s."), *BeforePath);
			return false;
		}
		if (!FPaths::FileExists(IniPath))
		{
			return true;
		}
		TArray<uint8> Bytes;
		if (!FFileHelper::LoadFileToArray(Bytes, *IniPath))
		{
			OutError = FString::Printf(TEXT("Could not read %s."), *IniPath);
			return false;
		}
		FString Current;
		FFileHelper::BufferToString(Current, Bytes.GetData(), Bytes.Num());
		const FString Eol = Current.Contains(TEXT("\r\n")) ? TEXT("\r\n") : TEXT("\n");
		TArray<FString> Lines;
		Current.ParseIntoArray(Lines, TEXT("\n"), false);
		// Track effective (active) PackageRedirects lines in [CoreRedirects] matching Unreal's FConfigFile::ProcessCommand:
		// '!' and '^' clear prior entries, '-' removes ONE exact trimmed-value match, and bare Set never evicts earlier lines
		// (since BaseEngine.ini can hold the first entry at runtime).
		struct FActiveLine
		{
			int32 LineIndex = INDEX_NONE;
			FString TrimmedLine;
			FString RawValue;
			FString OldNameRoot;
			FString NewName;
			bool bWildcard = false;
		};
		auto CollectActiveLines = [](const TArray<FString>& InLines)
		{
			TArray<FActiveLine> Result;
			bool bInSection = false;
			for (int32 Index = 0; Index < InLines.Num(); ++Index)
			{
				const FString Line = InLines[Index].TrimStartAndEnd();
				if (Line.StartsWith(TEXT("[")))
				{
					bInSection = IsCoreRedirectsSectionHeader(Line);
					continue;
				}
				if (!bInSection)
				{
					continue;
				}
				const FString Stripped = StripIniDoubleSlashComment(Line);
				TCHAR Prefix = TEXT('\0');
				FString RawValue;
				if (!ParsePackageRedirectLine(Stripped, Prefix, &RawValue))
				{
					continue;
				}
				if (Prefix == TEXT('!') || Prefix == TEXT('^'))
				{
					Result.Reset();
					continue;
				}
				if (Prefix == TEXT('-'))
				{
					const int32 MatchIdx = Result.IndexOfByPredicate([&RawValue](const FActiveLine& Entry)
					{
						return Entry.RawValue.Equals(RawValue, ESearchCase::CaseSensitive);
					});
					if (MatchIdx != INDEX_NONE)
					{
						Result.RemoveAt(MatchIdx);
					}
					continue;
				}
				const FString OldName = ReadRedirectFieldLoose(Stripped, TEXT("OldName"));
				const FString NewName = NormalizeContentPath(ReadRedirectFieldLoose(Stripped, TEXT("NewName")));
				const bool bWildcard = OldName.EndsWith(TEXT("..."));
				const FString OldNameRoot = NormalizeContentPath(bWildcard ? OldName.LeftChop(3) : OldName);
				if (OldNameRoot.IsEmpty())
				{
					continue;
				}
				Result.Add({ Index, Line, RawValue, OldNameRoot, NewName, bWildcard });
			}
			return Result;
		};

		TArray<FString> BeforeLines;
		Before.ParseIntoArray(BeforeLines, TEXT("\n"), false);
		const TArray<FActiveLine> BeforeActiveLines = CollectActiveLines(BeforeLines);
		const TArray<FActiveLine> ActiveLines = CollectActiveLines(Lines);

		TArray<int32> LinesToRemove;
		for (const FRedirectPair& Pair : Redirects)
		{
			FString Unused, Reason;
			if (AddRedirectToIniText(Before, Pair.OldRoot, Pair.NewRoot, Unused, Reason) != ERedirectEdit::Added)
			{
				continue;
			}
			const FString Generated = MakeRedirectLine(Pair.OldRoot, Pair.NewRoot);
			int32 BeforeExactCount = 0;
			TArray<FString> BeforeNonGeneratedLines;
			for (const FActiveLine& BeforeEntry : BeforeActiveLines)
			{
				if (!BeforeEntry.bWildcard || !BeforeEntry.OldNameRoot.Equals(Pair.OldRoot, ESearchCase::IgnoreCase))
				{
					continue;
				}
				if (BeforeEntry.TrimmedLine.Equals(Generated, ESearchCase::CaseSensitive))
				{
					++BeforeExactCount;
				}
				else
				{
					BeforeNonGeneratedLines.Add(BeforeEntry.TrimmedLine);
				}
			}

			TArray<int32> MatchingIndices;
			for (const FActiveLine& Entry : ActiveLines)
			{
				if (!Entry.bWildcard || !Entry.OldNameRoot.Equals(Pair.OldRoot, ESearchCase::IgnoreCase))
				{
					continue;
				}
				if (!Entry.TrimmedLine.Equals(Generated, ESearchCase::CaseSensitive))
				{
					const int32 PreExistingIdx = BeforeNonGeneratedLines.IndexOfByPredicate([&Entry](const FString& Line)
					{
						return Line.Equals(Entry.TrimmedLine, ESearchCase::CaseSensitive);
					});
					if (PreExistingIdx != INDEX_NONE)
					{
						BeforeNonGeneratedLines.RemoveAt(PreExistingIdx);
						continue;
					}
					OutError = FString::Printf(TEXT("The redirect from %s was edited since this job. Reconcile it before rolling back."), *Pair.OldRoot);
					return false;
				}
				MatchingIndices.Add(Entry.LineIndex);
			}

			const int32 MaxToRemove = FMath::Max(0, MatchingIndices.Num() - BeforeExactCount);
			for (int32 Offset = 0; Offset < MaxToRemove; ++Offset)
			{
				LinesToRemove.AddUnique(MatchingIndices[MatchingIndices.Num() - 1 - Offset]);
			}
		}
		const bool bChanged = !LinesToRemove.IsEmpty();
		if (OutHasChanges)
		{
			*OutHasChanges = bChanged;
		}
		if (bChanged)
		{
			LinesToRemove.Sort([](int32 A, int32 B) { return A > B; });
			for (int32 LineIndex : LinesToRemove)
			{
				Lines.RemoveAt(LineIndex);
			}

			// The move added [CoreRedirects] itself when the file had none. If nothing but blank lines is left in it, drop the
			// header too, so the file reads as it did before the move.
			const bool bBeforeHadSection = BeforeLines.ContainsByPredicate([](const FString& Line)
			{
				return IsCoreRedirectsSectionHeader(Line.TrimStartAndEnd());
			});
			TArray<int32> Headers;
			for (int32 Index = 0; Index < Lines.Num(); ++Index)
			{
				if (IsCoreRedirectsSectionHeader(Lines[Index].TrimStartAndEnd()))
				{
					Headers.Add(Index);
				}
			}
			if (!bBeforeHadSection && Headers.Num() == 1)
			{
				int32 SectionEnd = Headers[0] + 1;
				bool bEmpty = true;
				for (; SectionEnd < Lines.Num(); ++SectionEnd)
				{
					const FString Trimmed = Lines[SectionEnd].TrimStartAndEnd();
					if (Trimmed.StartsWith(TEXT("[")))
					{
						break;
					}
					if (!Trimmed.IsEmpty())
					{
						bEmpty = false;
						break;
					}
				}
				if (bEmpty)
				{
					const bool bAtEnd = SectionEnd == Lines.Num();
					Lines.RemoveAt(Headers[0], SectionEnd - Headers[0]);
					if (bAtEnd)
					{
						// Adding the section dropped the file's trailing blank lines (and the line break before them): put back
						// as many as it had.
						const auto CountTrailingBlank = [](const TArray<FString>& InLines)
						{
							int32 Count = 0;
							while (Count < InLines.Num() && InLines[InLines.Num() - 1 - Count].TrimStartAndEnd().IsEmpty())
							{
								++Count;
							}
							return Count;
						};
						Lines.SetNum(Lines.Num() - CountTrailingBlank(Lines));
						Lines.AddDefaulted(CountTrailingBlank(BeforeLines));
					}
				}
			}
		}
		if (!bWrite || !bChanged)
		{
			return true;
		}
		for (FString& Line : Lines)
		{
			Line.RemoveFromEnd(TEXT("\r"));
		}
		FFileHelper::EEncodingOptions Encoding = FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM;
		if (Bytes.Num() >= 2 && Bytes[0] == 0xff && Bytes[1] == 0xfe)
		{
			Encoding = FFileHelper::EEncodingOptions::ForceUnicode;
		}
		else if (Bytes.Num() >= 3 && Bytes[0] == 0xef && Bytes[1] == 0xbb && Bytes[2] == 0xbf)
		{
			Encoding = FFileHelper::EEncodingOptions::ForceUTF8;
		}
		const FString Temp = IniPath + TEXT(".assetmover.tmp");
		if (!FFileHelper::SaveStringToFile(FString::Join(Lines, *Eol), *Temp, Encoding) || !ReplaceFileAtomically(IniPath, Temp))
		{
			OutError = FString::Printf(TEXT("Could not update %s during rollback."), *IniPath);
			return false;
		}
		return true;
	}

	bool IsLoadProblem(ELogVerbosity::Type Verbosity, const FName& Category)
	{
		// MapCheck warnings during a load report data the engine dropped, for example "Foliage instances for a missing
		// static mesh have been removed"; LoadErrors reports objects it could not create, such as components whose
		// Blueprint class is missing. Saving would make either permanent.
		static const FName DataLossCategories[] =
		{
			TEXT("LogLinker"), TEXT("LogClass"), TEXT("LogProperty"), TEXT("LogUObjectGlobals"),
			TEXT("LogSerialization"), TEXT("LogStreaming"), TEXT("LogUObjectBase"), TEXT("MapCheck"), TEXT("LoadErrors"),
		};
		const ELogVerbosity::Type Level = static_cast<ELogVerbosity::Type>(Verbosity & ELogVerbosity::VerbosityMask);
		if (Level == ELogVerbosity::Fatal || Level == ELogVerbosity::Error)
		{
			return true;
		}
		if (Level != ELogVerbosity::Warning)
		{
			return false;
		}
		for (const FName& DataLossCategory : DataLossCategories)
		{
			if (Category == DataLossCategory)
			{
				return true;
			}
		}
		return false;
	}

	TArray<FString> FindLoadProblemsInLog(const FString& LogFilePath, int32 MaxLines)
	{
		TArray<FString> Problems;
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *LogFilePath, FFileHelper::EHashOptions::None, FILEREAD_AllowWrite | FILEREAD_Silent))
		{
			// Never read a missing or locked log as a clean one.
			Problems.Add(FString::Printf(TEXT("Could not read the log %s."), *LogFilePath));
			return Problems;
		}
		TArray<FString> Lines;
		Text.ParseIntoArrayLines(Lines, false);
		for (const FString& RawLine : Lines)
		{
			// "[2026.10.29-01.05.45:286][  0]LogLinker: Warning: ..." -> "LogLinker", "Warning".
			FString Line = RawLine;
			for (int32 Prefix = 0; Prefix < 2 && Line.StartsWith(TEXT("[")); ++Prefix)
			{
				const int32 Close = Line.Find(TEXT("]"));
				Line = Close == INDEX_NONE ? FString() : Line.Mid(Close + 1);
			}
			const int32 CategoryEnd = Line.Find(TEXT(": "));
			if (CategoryEnd <= 0 || Line.Left(CategoryEnd).Contains(TEXT(" ")))
			{
				continue;
			}
			const FString Category = Line.Left(CategoryEnd);
			const FString Rest = Line.Mid(CategoryEnd + 2);
			// The end-of-run summary repeats earlier lines under LogInit; those were counted already.
			if (Category == TEXT("LogInit"))
			{
				continue;
			}
			const ELogVerbosity::Type Verbosity = Rest.StartsWith(TEXT("Fatal:")) ? ELogVerbosity::Fatal
				: Rest.StartsWith(TEXT("Error:")) ? ELogVerbosity::Error
				: Rest.StartsWith(TEXT("Warning:")) ? ELogVerbosity::Warning
				: ELogVerbosity::Log;
			if (IsLoadProblem(Verbosity, FName(*Category)))
			{
				Problems.Add(Line.TrimStartAndEnd());
				if (Problems.Num() >= MaxLines)
				{
					break;
				}
			}
		}
		return Problems;
	}

	FChildLogEnd ParseChildLogEnd(const FString& LogText)
	{
		FChildLogEnd End;
		// Logged by the engine after the commandlet's Main returns, for example
		// "LogCore: Engine exit requested (reason: Commandlet ResavePackagesCommandlet_0 finished execution (result 0))".
		const FString ResultMarker = TEXT("finished execution (result ");
		const int32 ResultAt = LogText.Find(ResultMarker, ESearchCase::CaseSensitive, ESearchDir::FromEnd);
		if (ResultAt != INDEX_NONE)
		{
			const int32 NumberAt = ResultAt + ResultMarker.Len();
			int32 NumberEnd = NumberAt;
			if (NumberEnd < LogText.Len() && LogText[NumberEnd] == TEXT('-'))
			{
				++NumberEnd;
			}
			while (NumberEnd < LogText.Len() && FChar::IsDigit(LogText[NumberEnd]))
			{
				++NumberEnd;
			}
			const FString Number = LogText.Mid(NumberAt, NumberEnd - NumberAt);
			if (NumberEnd < LogText.Len() && LogText[NumberEnd] == TEXT(')') && Number.Len() > 0 && Number != TEXT("-"))
			{
				End.bCommandletFinished = true;
				End.CommandletResult = FCString::Atoi(*Number);
				End.bEngineExited = LogText.Find(TEXT("LogExit: Exiting."), ESearchCase::CaseSensitive, ESearchDir::FromStart, NumberEnd) != INDEX_NONE;
			}
		}
		End.bLogClosed = LogText.Contains(TEXT("Log file closed"), ESearchCase::CaseSensitive);
		return End;
	}

	FChildLogEnd ReadChildLogEnd(const FString& LogFilePath)
	{
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *LogFilePath, FFileHelper::EHashOptions::None, FILEREAD_AllowWrite | FILEREAD_Silent))
		{
			return FChildLogEnd();
		}
		return ParseChildLogEnd(Text);
	}

	bool HasLogClosed(const FString& LogFilePath)
	{
		TUniquePtr<FArchive> Reader(IFileManager::Get().CreateFileReader(*LogFilePath, FILEREAD_AllowWrite | FILEREAD_Silent));
		if (!Reader)
		{
			return false;
		}
		const int64 Size = Reader->TotalSize();
		const int64 TailSize = FMath::Min<int64>(Size, 4096);
		if (TailSize <= 0)
		{
			return false;
		}
		TArray<uint8> Tail;
		Tail.SetNumUninitialized(static_cast<int32>(TailSize));
		Reader->Seek(Size - TailSize);
		Reader->Serialize(Tail.GetData(), TailSize);
		const bool bReadOk = !Reader->IsError();
		Reader->Close();
		return bReadOk && CountTextOccurrences(Tail, TEXT("Log file closed")) > 0;
	}

	EProcessState GetProcessState(FProcHandle& Process, int32* OutExitCode)
	{
		int32 ExitCode = 0;
		const bool bHasExitCode = FPlatformProcess::GetProcReturnCode(Process, &ExitCode);
		if (bHasExitCode && OutExitCode)
		{
			*OutExitCode = ExitCode;
		}
		if (!FPlatformProcess::IsProcRunning(Process))
		{
			return EProcessState::Gone;
		}
		return bHasExitCode ? EProcessState::Exiting : EProcessState::Running;
	}

	EProcessState GetProcessState(uint32 ProcessId, int32* OutExitCode)
	{
#if PLATFORM_LINUX
		// On Linux, OpenProcess/GetProcReturnCode cannot query exit codes of non-child PIDs, and zombies still
		// respond to kill(pid, 0). Read /proc/<pid>/status so dead/zombie processes are reported as Gone.
		const FString StatusPath = FString::Printf(TEXT("/proc/%u/status"), ProcessId);
		errno = 0;
		std::FILE* StatusFile = std::fopen(TCHAR_TO_UTF8(*StatusPath), "rb");
		if (!StatusFile)
		{
			return (errno == EACCES || errno == EPERM) ? EProcessState::Running : EProcessState::Gone;
		}
		ANSICHAR LineBuf[256];
		bool bZombie = false;
		while (std::fgets(LineBuf, sizeof(LineBuf), StatusFile))
		{
			if (FCStringAnsi::Strncmp(LineBuf, "State:", 6) == 0)
			{
				const ANSICHAR* Cursor = LineBuf + 6;
				while (*Cursor == ' ' || *Cursor == '\t')
				{
					++Cursor;
				}
				bZombie = (*Cursor == 'Z' || *Cursor == 'X' || *Cursor == 'x');
				break;
			}
		}
		std::fclose(StatusFile);
		return bZombie ? EProcessState::Gone : EProcessState::Running;
#else
		FProcHandle Process = FPlatformProcess::OpenProcess(ProcessId);
		if (!Process.IsValid())
		{
			// No such process, or one this user may not query (then it is not one of this user's editors to wait for).
			return FPlatformProcess::IsApplicationRunning(ProcessId) ? EProcessState::Running : EProcessState::Gone;
		}
		const EProcessState State = GetProcessState(Process, OutExitCode);
		FPlatformProcess::CloseProc(Process);
		return State;
#endif
	}

	bool IsOsMetadataFilename(const FString& Filename)
	{
		const FString Clean = FPaths::GetCleanFilename(Filename);
		return Clean.Equals(TEXT(".DS_Store"), ESearchCase::IgnoreCase)
			|| Clean.Equals(TEXT("Thumbs.db"), ESearchCase::IgnoreCase)
			|| Clean.Equals(TEXT("desktop.ini"), ESearchCase::IgnoreCase)
			|| Clean.StartsWith(TEXT("._"), ESearchCase::CaseSensitive);
	}

	int32 CountNonMetadataFiles(const FString& Directory)
	{
		return GetNonMetadataDirStats(Directory).Files;
	}

	bool BuildBackupManifest(const FString& BackupDir, const TArray<FString>& Subdirs, FAssetMoverBackupManifest& OutManifest, FString& OutError)
	{
		OutManifest.Files.Reset();
		FString Root = FPaths::ConvertRelativePathToFull(BackupDir);
		FPaths::NormalizeDirectoryName(Root);
		IFileManager& Files = IFileManager::Get();
		TArray<uint8> Buffer;
		Buffer.SetNumUninitialized(64 * 1024);

		for (const FString& Subdir : Subdirs)
		{
			const FString SubdirFull = Root / Subdir;
			if (!Files.DirectoryExists(*SubdirFull))
			{
				OutError = FString::Printf(TEXT("Backup subfolder %s is missing while building the backup manifest."), *SubdirFull);
				return false;
			}
			TArray<FString> Found;
			if (!ListFilesWithoutLinks(SubdirFull, Found, &OutError))
			{
				return false;
			}
			Found.Sort();
			for (const FString& File : Found)
			{
				if (IsOsMetadataFilename(File))
				{
					continue;
				}
				FString FullFile = FPaths::ConvertRelativePathToFull(File);
				FPaths::NormalizeFilename(FullFile);
				if (!FullFile.StartsWith(Root + TEXT("/")))
				{
					OutError = FString::Printf(TEXT("Unexpected backup file path %s."), *FullFile);
					return false;
				}
				const int64 Size = Files.FileSize(*FullFile);
				const FMD5Hash Hash = FMD5Hash::HashFile(*FullFile, &Buffer);
				if (Size < 0 || !Hash.IsValid())
				{
					OutError = FString::Printf(TEXT("Could not hash backup file %s."), *FullFile);
					return false;
				}
				FAssetMoverBackupFile& Entry = OutManifest.Files.AddDefaulted_GetRef();
				Entry.RelativePath = FullFile.Mid(Root.Len() + 1);
				Entry.Size = Size;
				Entry.Hash = LexToString(Hash);
			}
		}
		return true;
	}

	bool BuildFolderManifest(const TArray<TPair<FString, FString>>& LabelledFolders, FAssetMoverBackupManifest& OutManifest, FString& OutError)
	{
		OutManifest.Files.Reset();
		IFileManager& Files = IFileManager::Get();
		TArray<uint8> Buffer;
		Buffer.SetNumUninitialized(64 * 1024);
		for (const TPair<FString, FString>& Folder : LabelledFolders)
		{
			FString Root = FPaths::ConvertRelativePathToFull(Folder.Value);
			FPaths::NormalizeDirectoryName(Root);
			if (!Files.DirectoryExists(*Root))
			{
				continue;
			}
			TArray<FString> Found;
			if (!ListFilesWithoutLinks(Root, Found, &OutError))
			{
				return false;
			}
			Found.Sort();
			for (const FString& File : Found)
			{
				if (IsOsMetadataFilename(File))
				{
					continue;
				}
				FString FullFile = FPaths::ConvertRelativePathToFull(File);
				FPaths::NormalizeFilename(FullFile);
				if (!FullFile.StartsWith(Root + TEXT("/")))
				{
					OutError = FString::Printf(TEXT("Unexpected file path %s."), *FullFile);
					return false;
				}
				const int64 Size = Files.FileSize(*FullFile);
				const FMD5Hash Hash = FMD5Hash::HashFile(*FullFile, &Buffer);
				if (Size < 0 || !Hash.IsValid())
				{
					OutError = FString::Printf(TEXT("Could not hash %s."), *FullFile);
					return false;
				}
				FAssetMoverBackupFile& Entry = OutManifest.Files.AddDefaulted_GetRef();
				Entry.RelativePath = Folder.Key / FullFile.Mid(Root.Len() + 1);
				Entry.Size = Size;
				Entry.Hash = LexToString(Hash);
			}
		}
		return true;
	}

	namespace
	{
		bool ListFilesStrictNoFollow(const FString& Directory, TArray<FString>& OutFiles, FString* OutError = nullptr)
		{
			auto Reject = [OutError](const FString& Path)
			{
				if (OutError)
				{
					*OutError = FString::Printf(TEXT("Cannot safely read %s. Remove symbolic links and junctions and check file permissions."), *Path);
				}
				return false;
			};
#if PLATFORM_WINDOWS
			FString Clean = FPaths::ConvertRelativePathToFull(Directory);
			FPaths::NormalizeDirectoryName(Clean);

			const FString WinPath = MakeWinLongPath(Clean);
			const DWORD Attrs = GetFileAttributesW(*WinPath);
			if (Attrs == INVALID_FILE_ATTRIBUTES
				|| IsWinReparseLinkOrJunction(WinPath, Attrs)
				|| (Attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
			{
				return Reject(Directory);
			}

			WIN32_FIND_DATAW FindData;
			const FString SearchPattern = WinPath + TEXT("\\*");
			HANDLE FindHandle = FindFirstFileW(*SearchPattern, &FindData);
			if (FindHandle == INVALID_HANDLE_VALUE)
			{
				return GetLastError() == ERROR_FILE_NOT_FOUND || Reject(Directory);
			}

			TArray<FString> Subdirs;
			do
			{
				if (FCString::Strcmp(FindData.cFileName, TEXT(".")) == 0
					|| FCString::Strcmp(FindData.cFileName, TEXT("..")) == 0)
				{
					continue;
				}
				if (FindData.dwFileAttributes == INVALID_FILE_ATTRIBUTES
					|| ((FindData.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0
						&& (FindData.dwReserved0 == 0 || IsLinkOrJunctionReparseTag(FindData.dwReserved0))))
				{
					FindClose(FindHandle);
					return Reject(Clean / FindData.cFileName);
				}
				const FString ChildPath = Clean / FindData.cFileName;
				if ((FindData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
				{
					Subdirs.Add(ChildPath);
				}
				else
				{
					OutFiles.Add(ChildPath);
				}
			}
			while (FindNextFileW(FindHandle, &FindData));

			const DWORD IterErr = GetLastError();
			FindClose(FindHandle);
			if (IterErr != ERROR_NO_MORE_FILES)
			{
				return Reject(Directory);
			}

			for (const FString& Subdir : Subdirs)
			{
				if (!ListFilesStrictNoFollow(Subdir, OutFiles, OutError))
				{
					return false;
				}
			}
			return true;
#elif PLATFORM_UNIX || PLATFORM_MAC
			FString Clean = Directory;
			FPaths::NormalizeDirectoryName(Clean);
			while (Clean.Len() > 1 && Clean.EndsWith(TEXT("/")))
			{
				Clean.LeftChopInline(1);
			}
			if (Clean.IsEmpty())
			{
				return Reject(Directory);
			}
			const FTCHARToUTF8 PathUtf8(*Clean);
			struct stat DirStat;
			if (lstat(PathUtf8.Get(), &DirStat) != 0 || S_ISLNK(DirStat.st_mode) || !S_ISDIR(DirStat.st_mode))
			{
				return Reject(Directory);
			}

			DIR* Dir = opendir(PathUtf8.Get());
			if (!Dir)
			{
				return Reject(Directory);
			}
			TArray<FString> ChildNames;
			for (;;)
			{
				errno = 0;
				dirent* Entry = readdir(Dir);
				if (!Entry)
				{
					break;
				}
				if (FCStringAnsi::Strcmp(Entry->d_name, ".") != 0 && FCStringAnsi::Strcmp(Entry->d_name, "..") != 0)
				{
					ChildNames.Add(UTF8_TO_TCHAR(Entry->d_name));
				}
			}
			const int ReadErr = errno;
			if (closedir(Dir) != 0 || ReadErr != 0)
			{
				return Reject(Directory);
			}

			for (const FString& ChildName : ChildNames)
			{
				const FString ChildPath = Clean / ChildName;
				const FTCHARToUTF8 ChildUtf8(*ChildPath);
				struct stat ChildStat;
				if (lstat(ChildUtf8.Get(), &ChildStat) != 0 || S_ISLNK(ChildStat.st_mode))
				{
					return Reject(ChildPath);
				}
				if (S_ISDIR(ChildStat.st_mode))
				{
					if (!ListFilesStrictNoFollow(ChildPath, OutFiles, OutError))
					{
						return false;
					}
				}
				else if (S_ISREG(ChildStat.st_mode))
				{
					OutFiles.Add(ChildPath);
				}
				else
				{
					return Reject(ChildPath);
				}
			}
			return true;
#else
			if (!IFileManager::Get().DirectoryExists(*Directory))
			{
				return Reject(Directory);
			}
			IFileManager::Get().FindFilesRecursive(OutFiles, *Directory, TEXT("*"), true, false, false);
			return true;
#endif
		}
	}

	bool VerifyBackupManifest(const FString& BackupDir, const FAssetMoverBackupManifest& Manifest, FString& OutError, const TArray<FString>* AllowedSubdirs)
	{
		if (Manifest.Files.IsEmpty())
		{
			OutError = TEXT("Backup verification failed: backup manifest has no recorded files.");
			return false;
		}
		FString Root = FPaths::ConvertRelativePathToFull(BackupDir);
		FPaths::NormalizeDirectoryName(Root);
		if (IsPathSymlinkOrReparsePoint(Root))
		{
			OutError = FString::Printf(TEXT("Backup verification failed: backup folder %s is a symbolic link or reparse point."), *Root);
			return false;
		}
		const FString CanonicalRoot = CanonicalProjectPath(Root);
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		IFileManager& Files = IFileManager::Get();
		TArray<uint8> Buffer;
		Buffer.SetNumUninitialized(64 * 1024);

		auto MakePathKey = [](FString Rel)
		{
			FPaths::NormalizeFilename(Rel);
#if PLATFORM_WINDOWS
			Rel.ToLowerInline();
#endif
			return Rel;
		};

		// Exact keys: Windows keys are lowercased above, and elsewhere names that differ only in case are different files.
		FExactStringSet RecordedPaths;
		RecordedPaths.Reserve(Manifest.Files.Num());
		bool bHasSourceFile = false;
		for (const FAssetMoverBackupFile& Entry : Manifest.Files)
		{
			if (Entry.RelativePath.IsEmpty() || Entry.Hash.IsEmpty() || Entry.Size < 0)
			{
				OutError = TEXT("Backup verification failed: backup manifest contains an invalid entry.");
				return false;
			}
			FString FullPath = FPaths::ConvertRelativePathToFull(Root / Entry.RelativePath);
			FPaths::NormalizeFilename(FullPath);
			if (!FPaths::IsUnderDirectory(FullPath, Root)
				|| FullPath.Equals(Root, Case))
			{
				OutError = FString::Printf(TEXT("Backup verification failed: backup manifest entry %s escapes the backup folder."), *Entry.RelativePath);
				return false;
			}
			if (IsPathSymlinkOrReparsePoint(FullPath))
			{
				OutError = FString::Printf(TEXT("Backup verification failed: backup file %s is a symbolic link or reparse point."), *FullPath);
				return false;
			}
			const FString CanonicalFullPath = CanonicalProjectPath(FullPath);
			if (CanonicalFullPath.Equals(CanonicalRoot, Case) || !FPaths::IsUnderDirectory(CanonicalFullPath, CanonicalRoot))
			{
				OutError = FString::Printf(TEXT("Backup verification failed: backup manifest entry %s escapes the backup folder."), *Entry.RelativePath);
				return false;
			}
			if (Entry.RelativePath.StartsWith(TEXT("Source/"), Case))
			{
				bHasSourceFile = true;
			}
			if (!Files.FileExists(*FullPath))
			{
				OutError = FString::Printf(TEXT("Backup verification failed: backup file %s is missing."), *FullPath);
				return false;
			}
			const int64 ActualSize = Files.FileSize(*FullPath);
			if (ActualSize != Entry.Size)
			{
				OutError = FString::Printf(TEXT("Backup verification failed: backup file %s changed size (%lld versus %lld bytes recorded)."), *FullPath, ActualSize, Entry.Size);
				return false;
			}
			const FMD5Hash ActualHash = FMD5Hash::HashFile(*FullPath, &Buffer);
			if (!ActualHash.IsValid() || LexToString(ActualHash) != Entry.Hash)
			{
				OutError = FString::Printf(TEXT("Backup verification failed: backup file %s content does not match the recorded hash."), *FullPath);
				return false;
			}
			RecordedPaths.Add(MakePathKey(FullPath.Mid(Root.Len() + 1)));
		}
		if (!bHasSourceFile)
		{
			OutError = TEXT("Backup verification failed: backup manifest does not record any Source files.");
			return false;
		}

		// Reject unrecorded restore folders and extra non-metadata files so rollback never publishes unverified content.
		if (IsPathSymlinkOrReparsePoint(Root / TEXT("Replaced")))
		{
			OutError = FString::Printf(TEXT("Backup verification failed: backup folder %s is a symbolic link or reparse point."), *(Root / TEXT("Replaced")));
			return false;
		}
		static const TCHAR* RestoreSubdirs[] =
		{
			TEXT("Source"),
			TEXT("ExternalActors"),
			TEXT("ExternalObjects"),
			TEXT("Replaced/Content"),
			TEXT("Replaced/ExternalActors"),
			TEXT("Replaced/ExternalObjects"),
		};
		for (const TCHAR* Subdir : RestoreSubdirs)
		{
			const FString SubdirFull = Root / Subdir;
			if (IsPathSymlinkOrReparsePoint(SubdirFull))
			{
				OutError = FString::Printf(TEXT("Backup verification failed: backup folder %s is a symbolic link or reparse point."), *SubdirFull);
				return false;
			}
			if (!Files.DirectoryExists(*SubdirFull))
			{
				continue;
			}
			if (AllowedSubdirs && !AllowedSubdirs->IsEmpty() && !AllowedSubdirs->Contains(Subdir))
			{
				OutError = FString::Printf(TEXT("Backup verification failed: unexpected backup folder %s is not recorded in this job's backup."), *SubdirFull);
				return false;
			}
			TArray<FString> Found;
			if (!ListFilesStrictNoFollow(SubdirFull, Found))
			{
				OutError = FString::Printf(TEXT("Backup verification failed: backup folder %s contains a symbolic link, reparse point, or unreadable entry."), *SubdirFull);
				return false;
			}
			for (const FString& File : Found)
			{
				if (IsOsMetadataFilename(File))
				{
					continue;
				}
				FString FullFile = FPaths::ConvertRelativePathToFull(File);
				FPaths::NormalizeFilename(FullFile);
				if (!FullFile.StartsWith(Root + TEXT("/")) || !RecordedPaths.Contains(MakePathKey(FullFile.Mid(Root.Len() + 1))))
				{
					OutError = FString::Printf(TEXT("Backup verification failed: unexpected file %s in the backup is not recorded in the backup manifest."), *FullFile);
					return false;
				}
			}
		}
		return true;
	}

	// The editor asks for sizes before preflight. Never descend through a link even for an estimate.
	static FDirStats MeasureFiles(const TArray<FString>& Files, bool bSkipMetadata = false)
	{
		FDirStats Stats;
		for (const FString& File : Files)
		{
			if (!bSkipMetadata || !IsOsMetadataFilename(File))
			{
				++Stats.Files;
				Stats.Bytes += FMath::Max<int64>(0, IFileManager::Get().FileSize(*File));
			}
		}
		return Stats;
	}

	FDirStats GetDirStats(const FString& Directory)
	{
		TArray<FString> Files;
		return ListFilesWithoutLinks(Directory, Files) ? MeasureFiles(Files) : FDirStats();
	}

	bool DirectoryHasFiles(const FString& Directory)
	{
		// An unreadable or linked tree cannot be treated as empty.
		TArray<FString> Files;
		return IFileManager::Get().DirectoryExists(*Directory) && (!ListFilesWithoutLinks(Directory, Files) || !Files.IsEmpty());
	}

	bool CopyDirectory(const FString& From, const FString& To, FString& OutError)
	{
		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
		if (!PlatformFile.DirectoryExists(*From))
		{
			OutError = FString::Printf(TEXT("Cannot copy %s: it does not exist."), *From);
			return false;
		}
		if (PlatformFile.DirectoryExists(*To))
		{
			OutError = FString::Printf(TEXT("Cannot copy to %s: it already exists."), *To);
			return false;
		}
		// Recheck here: a snapshot or a resumed copy can run independently of pack preflight.
		TArray<FString> Files;
		if (!ListFilesWithoutLinks(From, Files, &OutError))
		{
			return false;
		}
		Files.Reset();
		PlatformFile.CreateDirectoryTree(*To);
		if (!PlatformFile.CopyDirectoryTree(*To, *From, false))
		{
			OutError = FString::Printf(TEXT("Copying %s to %s failed."), *From, *To);
			return false;
		}
		// Compare both trees after the copy to catch files added or resized during it.
		if (!ListFilesWithoutLinks(From, Files, &OutError))
		{
			return false;
		}
		const FDirStats Source = MeasureFiles(Files);
		Files.Reset();
		if (!ListFilesWithoutLinks(To, Files, &OutError))
		{
			return false;
		}
		const FDirStats Copy = MeasureFiles(Files);
		if (Source.Files != Copy.Files || Source.Bytes != Copy.Bytes)
		{
			OutError = FString::Printf(TEXT("Copy of %s is incomplete: %d files / %lld bytes versus %d / %lld."),
				*From, Copy.Files, Copy.Bytes, Source.Files, Source.Bytes);
			return false;
		}
		return true;
	}

	bool MoveDirectory(const FString& From, const FString& To, FString& OutError)
	{
		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
		const bool bPending = HasPendingDirectoryMove(From, To);
		if (!bPending && !PlatformFile.DirectoryExists(*From))
		{
			OutError = FString::Printf(TEXT("Cannot move %s: it does not exist."), *From);
			return false;
		}
		if ((!bPending && PlatformFile.DirectoryExists(*To)) || PlatformFile.FileExists(*To))
		{
			OutError = FString::Printf(TEXT("Cannot move to %s: it already exists."), *To);
			return false;
		}
		PlatformFile.CreateDirectoryTree(*FPaths::GetPath(To));
		if (!bPending && RenameDirectory(From, To))
		{
			return true;
		}

		const FString Staged = To + TEXT(".assetmover-copy");
		const FString Retired = From + TEXT(".assetmover-retired");
		const FString Marker = DirectoryMoveMarker(To);
		// Cleanup may have stopped partway through deleting the retired source. Every file still there
		// must have an identical published copy before we discard it.
		if (bPending && PlatformFile.DirectoryExists(*To) && (PlatformFile.DirectoryExists(*Staged)
			|| (PlatformFile.DirectoryExists(*From) && (PlatformFile.DirectoryExists(*Retired) || !HaveIdenticalFiles(From, To)))
			|| (PlatformFile.DirectoryExists(*Retired) && !HaveIdenticalSubsetFiles(Retired, To))))
		{
			OutError = FString::Printf(TEXT("Files changed during the interrupted move from %s to %s. Both copies were kept."), *From, *To);
			return false;
		}
		if (!bPending)
		{
			if (PlatformFile.DirectoryExists(*Staged) || PlatformFile.DirectoryExists(*Retired)
				|| PlatformFile.FileExists(*Marker) || !WriteTextAtomically(Marker, From))
			{
				OutError = FString::Printf(TEXT("Could not reserve staging paths for %s."), *To);
				return false;
			}
			UE_LOG(LogAssetMover, Display, TEXT("Rename of %s failed; staging a copy at %s."), *From, *Staged);
		}
		if (!PlatformFile.DirectoryExists(*To))
		{
			if (!DeleteDirectory(Staged, OutError) || !CopyDirectory(From, Staged, OutError))
			{
				return false;
			}
			if (!HaveIdenticalFiles(From, Staged))
			{
				OutError = FString::Printf(TEXT("The staged copy at %s could not be verified. The original was kept at %s."), *Staged, *From);
				return false;
			}
			if (!RenameDirectory(Staged, To))
			{
				OutError = FString::Printf(TEXT("Could not publish the staged directory %s at %s."), *Staged, *To);
				return false;
			}
		}
		if (PlatformFile.DirectoryExists(*From) && !RenameDirectory(From, Retired))
		{
			OutError = FString::Printf(TEXT("Published %s but could not retire %s. Resume to try again."), *To, *From);
			return false;
		}
		if (!DeleteDirectory(Retired, OutError) || !IFileManager::Get().Delete(*Marker))
		{
			if (OutError.IsEmpty())
			{
				OutError = FString::Printf(TEXT("Could not remove the move journal %s."), *Marker);
			}
			return false;
		}
		return true;
	}

	bool HaveIdenticalFiles(const FString& A, const FString& B)
	{
		FString NormA = FPaths::ConvertRelativePathToFull(A);
		FString NormB = FPaths::ConvertRelativePathToFull(B);
		FPaths::NormalizeDirectoryName(NormA);
		FPaths::NormalizeDirectoryName(NormB);
		TArray<FString> AFiles, BFiles;
		if (!ListFilesStrictNoFollow(NormA, AFiles) || !ListFilesStrictNoFollow(NormB, BFiles))
		{
			return false;
		}
		AFiles.RemoveAll([](const FString& File) { return IsOsMetadataFilename(File); });
		BFiles.RemoveAll([](const FString& File) { return IsOsMetadataFilename(File); });
		if (AFiles.Num() != BFiles.Num())
		{
			return false;
		}
		TArray<uint8> Buffer;
		// HashFile only allocates scratch space when no buffer is supplied.
		Buffer.SetNumUninitialized(64 * 1024);
		for (const FString& File : AFiles)
		{
			const FString Other = NormB / File.Mid(NormA.Len() + 1);
			if (!FPaths::FileExists(Other))
			{
				return false;
			}
			const FMD5Hash Hash = FMD5Hash::HashFile(*File, &Buffer);
			if (!Hash.IsValid() || Hash != FMD5Hash::HashFile(*Other, &Buffer))
			{
				return false;
			}
		}
		return true;
	}

	FDirStats GetNonMetadataDirStats(const FString& Directory)
	{
		TArray<FString> Files;
		return ListFilesWithoutLinks(Directory, Files) ? MeasureFiles(Files, true) : FDirStats();
	}

	const TCHAR* const StoppedBeforeStartDetail = TEXT("Stopped before it began.");

	bool StageNeverStarted(const FAssetMoverStage& Stage)
	{
		return Stage.Status == TEXT("pending") || Stage.Status == TEXT("skipped")
			|| (Stage.Status == TEXT("stopped") && Stage.Detail == StoppedBeforeStartDetail);
	}

	bool MayHaveMoved(const FString& JobDir, const FAssetMoverReport& Report)
	{
		const FAssetMoverStage* MoveStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Move"); });
		if (!MoveStage || StageNeverStarted(*MoveStage))
		{
			return false;
		}
		return MoveStage->Status == TEXT("done") || !Report.bTracksMoveStart || FPaths::FileExists(JobDir / TEXT("move-started.txt"));
	}

	bool DidJobRun(const FString& JobDir)
	{
		for (const TCHAR* Name : { TEXT("report.json"), TEXT("progress.json"), TEXT("report.md"), TEXT("inventory.json"), TEXT("backup-manifest.json"),
			TEXT("clear-started.txt"), TEXT("move-started.txt"), TEXT("restore-in-progress.txt"), TEXT("DefaultEngine.ini.before"),
			TEXT("rollback-before.json"), TEXT("package-snapshot/filename.txt") })
		{
			if (FPaths::FileExists(JobDir / Name))
			{
				return true;
			}
		}
		for (const TCHAR* Name : { TEXT("snapshots"), TEXT("rollback"), TEXT("parked") })
		{
			if (FPaths::DirectoryExists(JobDir / Name))
			{
				return true;
			}
		}
		return false;
	}

	bool HasClearedDestination(const FString& JobDir, const FAssetMoverReport& Report)
	{
		if (!JobDir.IsEmpty() && FPaths::FileExists(JobDir / TEXT("clear-started.txt")))
		{
			return true;
		}
		const FAssetMoverStage* ClearStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("ClearDestination"); });
		if (!ClearStage || StageNeverStarted(*ClearStage)
			|| Report.Warnings.ContainsByPredicate([](const FString& Warning) { return Warning.Contains(TEXT("nothing will be replaced")); }))
		{
			return false;
		}
		if (ClearStage->Status == TEXT("done"))
		{
			return true;
		}
		// A stage from the current code records StartedUtc when it begins and writes clear-started.txt before it deletes anything,
		// so without the marker it refused first. A report without StartedUtc comes from a build that wrote no marker (v0.1.0): a
		// clear that crashed while running, failed part way (a locked file) or was stopped mid-way may already have deleted files.
		return ClearStage->StartedUtc.IsEmpty()
			&& (ClearStage->Status == TEXT("running") || ClearStage->Status == TEXT("failed") || ClearStage->Status == TEXT("stopped"));
	}

	FString GetContentChangedUtc(const FString& JobDir, const FAssetMoverReport& Report, bool bUnknownIsLatest)
	{
		FString Latest;
		bool bChanged = false;
		auto Consider = [&Report, &Latest, &bChanged, bUnknownIsLatest](const FAssetMoverStage* Stage)
		{
			bChanged = true;
			// The last time the stage began or finished. UpdatedUtc is not used for a stage with either time, because every save of
			// the report refreshes it (a failed resume would make an old move look new); a stale FinishedUtc of an earlier attempt
			// does not hide a later run, whose StartedUtc is newer.
			FString When;
			if (Stage)
			{
				When = Stage->StartedUtc;
				if (Stage->FinishedUtc > When)
				{
					When = Stage->FinishedUtc;
				}
			}
			if (When.IsEmpty())
			{
				// A stage from a report without stage times (v0.1.0) changed files at some point between the job's start and its last
				// report save: take whichever end the caller needs to stay on the safe side.
				// LegacyUpdatedUtc is the last save before this version touched the report; later saves (a refused rollback, a
				// failed resume) changed no content through this stage.
				const FString& LastLegacySave = Report.LegacyUpdatedUtc.IsEmpty() ? Report.UpdatedUtc : Report.LegacyUpdatedUtc;
				When = bUnknownIsLatest ? LastLegacySave : Report.StartedUtc;
			}
			if (When > Latest)
			{
				Latest = When;
			}
		};
		// A Move that failed or stopped before it moved anything (no move-started.txt, MayHaveMoved) changed nothing.
		const FAssetMoverStage* MoveStage = Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("Move"); });
		if (MoveStage && MayHaveMoved(JobDir, Report))
		{
			Consider(MoveStage);
		}
		if (HasClearedDestination(JobDir, Report))
		{
			Consider(Report.Stages.FindByPredicate([](const FAssetMoverStage& Stage) { return Stage.Name == TEXT("ClearDestination"); }));
		}
		return (bChanged && !Latest.IsEmpty()) ? Latest : Report.StartedUtc;
	}

	namespace
	{
		bool ResolveContentPathOnDisk(const FString& ContentPath, FString& OutDirectory);

		/** True when two folders on disk are the same or one holds the other (after resolving links). */
		bool DiskDirectoriesNest(const FString& A, const FString& B)
		{
			const FString CanonA = CanonicalProjectPath(A);
			const FString CanonB = CanonicalProjectPath(B);
			const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
			return CanonA.Equals(CanonB, Case) || FPaths::IsUnderDirectory(CanonA, CanonB) || FPaths::IsUnderDirectory(CanonB, CanonA);
		}

		/**
		 * True when a folder of job A and a folder of job B share files on disk, comparing every known location of each: where its
		 * content path resolves now and where the job recorded it when it ran (SourceDiskDir/DestinationDiskDir). A plugin that was
		 * removed or whose content root was pointed elsewhere since changes where a path resolves, not where the files were.
		 */
		bool JobFoldersOverlapOnDisk(const FString (&APaths)[2], const FString (&ADirs)[2], const FString (&BPaths)[2], const FString (&BDirs)[2])
		{
			auto Locations = [](const FString& Path, const FString& Recorded)
			{
				TArray<FString, TInlineAllocator<2>> Out;
				FString Now;
				if (ResolveContentPathOnDisk(Path, Now))
				{
					Out.Add(Now);
				}
				if (!Recorded.IsEmpty())
				{
					Out.Add(Recorded);
				}
				return Out;
			};
			for (int32 AIndex = 0; AIndex < 2; ++AIndex)
			{
				const auto ALocations = Locations(APaths[AIndex], ADirs[AIndex]);
				for (int32 BIndex = 0; BIndex < 2; ++BIndex)
				{
					for (const FString& BLocation : Locations(BPaths[BIndex], BDirs[BIndex]))
					{
						for (const FString& ALocation : ALocations)
						{
							if (DiskDirectoriesNest(ALocation, BLocation))
							{
								return true;
							}
						}
					}
				}
			}
			return false;
		}
	}

	bool IsLaterOverlappingJob(const FAssetMoverJob& ThisJob, const FAssetMoverReport& ThisReport, const FString& OtherJobId, const FAssetMoverReport& OtherReport)
	{
		if (OtherJobId == ThisJob.JobId || OtherReport.Status == TEXT("rolled_back"))
		{
			return false;
		}
		const FString OtherJobDir = GetJobDirectory(OtherJobId);
		if (OtherReport.Job.Source.IsEmpty() || OtherReport.Job.Destination.IsEmpty())
		{
			// Without its folders nothing can be compared. A job that started deleting a destination may have left the project
			// without content another job relies on, so it counts (fail closed) until its report is repaired or its folder deleted.
			return FPaths::FileExists(OtherJobDir / TEXT("clear-started.txt"));
		}
		const bool bMoved = MayHaveMoved(OtherJobDir, OtherReport);
		// A ClearDestination that refused before deleting anything changed nothing.
		if (!bMoved && !HasClearedDestination(OtherJobDir, OtherReport))
		{
			return false;
		}
		// Ordered by when each job last changed content, not when it started: a job stopped early and resumed later moved its files
		// long after it started. Unknown stage times (v0.1.0 reports) lean the safe way (the other job late, this one early; this
		// job's own UpdatedUtc is refreshed by the run asking), and an unreadable time counts as later. ISO-8601 UTC strings order
		// as text.
		const FString OtherChanged = GetContentChangedUtc(OtherJobDir, OtherReport, true);
		const FString ThisChanged = GetContentChangedUtc(GetJobDirectory(ThisJob.JobId), ThisReport, false);
		if (!OtherChanged.IsEmpty() && OtherChanged < ThisChanged)
		{
			return false;
		}
		for (const FString& Path : { OtherReport.Job.Source, OtherReport.Job.Destination })
		{
			// A path on a mount that is not loaded is compared through its plugin's folder on disk (ContentPathsOverlap).
			if (ContentPathsOverlap(Path, ThisJob.Source, true) || ContentPathsOverlap(Path, ThisJob.Destination, true))
			{
				return true;
			}
		}
		// A plugin removed or pointed elsewhere since a job ran changes where its paths resolve, not where its files are: also
		// compare through the folders each job recorded when it ran.
		const FString OtherPaths[2] = { OtherReport.Job.Source, OtherReport.Job.Destination };
		const FString OtherDirs[2] = { OtherReport.SourceDiskDir, OtherReport.DestinationDiskDir };
		const FString ThisPaths[2] = { ThisJob.Source, ThisJob.Destination };
		const FString ThisDirs[2] = { ThisReport.SourceDiskDir, ThisReport.DestinationDiskDir };
		return JobFoldersOverlapOnDisk(OtherPaths, OtherDirs, ThisPaths, ThisDirs);
	}

	FString DescribeUnreadableJobReport(const FString& JobId)
	{
		const FString JobDir = GetJobDirectory(JobId);
		FAssetMoverReport Report;
		if (LoadJson(Report, JobDir / TEXT("report.json")) && !Report.Job.Source.IsEmpty() && !Report.Job.Destination.IsEmpty())
		{
			return FString();
		}
		return FString::Printf(TEXT("Job %s may have changed these folders (it started deleting a destination, or its job.json names overlapping folders), but its report cannot be read or names no folders, so it cannot be told whether it did or when. Repair %s or delete the job folder %s if you are sure it no longer matters, then try again."),
			*JobId, *(JobDir / TEXT("report.json")), *JobDir);
	}

	namespace
	{
		/**
		 * The folder on disk for ContentPath: through its mount when that is loaded, otherwise through the discovered plugin (enabled
		 * or not) whose name is the first path segment. False when neither exists, so nothing on disk can be that folder.
		 */
		bool ResolveContentPathOnDisk(const FString& ContentPath, FString& OutDirectory)
		{
			if (ContentPathToDirectory(ContentPath, OutDirectory))
			{
				return true;
			}
			FString Mount, Relative;
			if (!SplitMount(ContentPath, Mount, Relative) || Mount.Len() < 3)
			{
				return false;
			}
			const FString PluginName = Mount.Mid(1, Mount.Len() - 2);
			const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(PluginName);
			if (!Plugin.IsValid())
			{
				return false;
			}
			FString Directory = FPaths::ConvertRelativePathToFull(Plugin->GetContentDir());
			if (!Relative.IsEmpty())
			{
				Directory = Directory / Relative;
			}
			FPaths::NormalizeDirectoryName(Directory);
			OutDirectory = MoveTemp(Directory);
			return true;
		}
	}

	bool ContentPathsOverlap(const FString& A, const FString& B, bool bAssumeOverlapIfUnresolvable)
	{
		if (IsUnderContentPath(A, B) || IsUnderContentPath(B, A))
		{
			return true;
		}
		FString MountA, RelativeA, MountB, RelativeB;
		if (!SplitMount(A, MountA, RelativeA) || !SplitMount(B, MountB, RelativeB))
		{
			// Not a content path at all: nothing can be said about it.
			return bAssumeOverlapIfUnresolvable;
		}
		// Two mount names can reach the same folder (for example a plugin whose Content is a link into the project). A mount that is
		// not loaded (a disabled plugin) is compared through its plugin's Content folder. When no mount and no plugin of that name
		// exist, nothing on disk can be that folder, so only the name check above applies.
		FString DirA, DirB;
		if (!ResolveContentPathOnDisk(A, DirA) || !ResolveContentPathOnDisk(B, DirB))
		{
			return false;
		}
		const FString CanonA = CanonicalProjectPath(DirA);
		const FString CanonB = CanonicalProjectPath(DirB);
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		return CanonA.Equals(CanonB, Case) || FPaths::IsUnderDirectory(CanonA, CanonB) || FPaths::IsUnderDirectory(CanonB, CanonA);
	}

	FString FindInterruptedRollbackOverlap(const FString& Source, const FString& Destination, const FString& ExcludeJobId, const FAssetMoverReport* ThisReport)
	{
		const FString ThisPaths[2] = { Source, Destination };
		const FString ThisDirs[2] = { ThisReport ? ThisReport->SourceDiskDir : FString(), ThisReport ? ThisReport->DestinationDiskDir : FString() };
		auto PathsFor = [](const FString& Src, const FString& Dst)
		{
			return TArray<FString>{ Src, Dst, GetExternalActorsPath(Src), GetExternalObjectsPath(Src), GetExternalActorsPath(Dst), GetExternalObjectsPath(Dst) };
		};
		const TArray<FString> Mine = PathsFor(Source, Destination);
		TArray<FString> JobIds;
		IFileManager::Get().FindFiles(JobIds, *(GetJobsDirectory() / TEXT("*")), false, true);
		for (const FString& Id : JobIds)
		{
			if (Id == ExcludeJobId || !FPaths::FileExists(GetJobDirectory(Id) / TEXT("rollback/started.txt")))
			{
				continue;
			}
			FAssetMoverReport Other;
			if (!LoadJson(Other, GetJobDirectory(Id) / TEXT("report.json")) || Other.Job.Source.IsEmpty() || Other.Job.Destination.IsEmpty())
			{
				// A rollback began but what it touches cannot be read: assume it overlaps.
				return Id;
			}
			if (Other.Status == TEXT("rolled_back"))
			{
				continue;
			}
			for (const FString& Theirs : PathsFor(Other.Job.Source, Other.Job.Destination))
			{
				for (const FString& Path : Mine)
				{
					if (ContentPathsOverlap(Path, Theirs, true))
					{
						return Id;
					}
				}
			}
			// Also where the files were when each job ran (a plugin removed or pointed elsewhere since).
			const FString OtherPaths[2] = { Other.Job.Source, Other.Job.Destination };
			const FString OtherDirs[2] = { Other.SourceDiskDir, Other.DestinationDiskDir };
			if (JobFoldersOverlapOnDisk(OtherPaths, OtherDirs, ThisPaths, ThisDirs))
			{
				return Id;
			}
		}
		return FString();
	}

	bool ListFilesWithoutLinks(const FString& Directory, TArray<FString>& OutFiles, FString* OutError)
	{
		return ListFilesStrictNoFollow(Directory, OutFiles, OutError);
	}

	bool HasLinkedPathComponent(const FString& Path, const FString& StopAt)
	{
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		FString Current = FPaths::ConvertRelativePathToFull(Path);
		FString Stop = FPaths::ConvertRelativePathToFull(StopAt);
		FPaths::NormalizeDirectoryName(Current);
		FPaths::NormalizeDirectoryName(Stop);
		if (!Current.Equals(Stop, Case) && !FPaths::IsUnderDirectory(Current, Stop))
		{
			// Not contained by StopAt, so it cannot be vouched for.
			return true;
		}
		while (!Current.IsEmpty())
		{
			if (IsPathSymlinkOrReparsePoint(Current))
			{
				return true;
			}
			if (Current.Equals(Stop, Case))
			{
				break;
			}
			const FString Parent = FPaths::GetPath(Current);
			if (Parent.Equals(Current, Case))
			{
				break;
			}
			Current = Parent;
		}
		return false;
	}

	bool HaveIdenticalSubsetFiles(const FString& SubsetDir, const FString& SupersetDir)
	{
		FString NormSubset = FPaths::ConvertRelativePathToFull(SubsetDir);
		FString NormSuperset = FPaths::ConvertRelativePathToFull(SupersetDir);
		FPaths::NormalizeDirectoryName(NormSubset);
		FPaths::NormalizeDirectoryName(NormSuperset);
		while (NormSubset.Len() > 1 && NormSubset.EndsWith(TEXT("/")))
		{
			NormSubset.LeftChopInline(1);
		}
		while (NormSuperset.Len() > 1 && NormSuperset.EndsWith(TEXT("/")))
		{
			NormSuperset.LeftChopInline(1);
		}
		TArray<FString> SubsetFiles;
		if (!ListFilesStrictNoFollow(NormSubset, SubsetFiles))
		{
			return false;
		}
		TArray<uint8> Buffer;
		Buffer.SetNumUninitialized(64 * 1024);
		for (const FString& File : SubsetFiles)
		{
			if (IsOsMetadataFilename(File))
			{
				continue;
			}
			const FString Relative = File.Mid(NormSubset.Len() + 1);
			const FString Other = NormSuperset / Relative;
			// The comparison copy must be real files: a linked folder or file could stand in for a backup that was never taken.
			if (HasLinkedPathComponent(Other, NormSuperset) || !FPaths::FileExists(Other))
			{
				return false;
			}
			const FMD5Hash Hash = FMD5Hash::HashFile(*File, &Buffer);
			if (!Hash.IsValid() || Hash != FMD5Hash::HashFile(*Other, &Buffer))
			{
				return false;
			}
		}
		return true;
	}

	bool HasPendingDirectoryMove(const FString& From, const FString& To)
	{
		FString RecordedSource;
		return FFileHelper::LoadFileToString(RecordedSource, *DirectoryMoveMarker(To), FFileHelper::EHashOptions::None, FILEREAD_Silent)
			&& RecordedSource.Equals(From, PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive);
	}

	bool CleanupDirectoryMoveArtifacts(const FString& From, const FString& To, FString& OutError)
	{
		// Only remove staging paths when a publish marker proves Asset Mover created them for From -> To.
		if (!HasPendingDirectoryMove(From, To))
		{
			return true;
		}
		IFileManager& Files = IFileManager::Get();
		const FString Staged = To + TEXT(".assetmover-copy");
		const FString Retired = From + TEXT(".assetmover-retired");
		const FString Marker = DirectoryMoveMarker(To);
		if (!DeleteDirectory(Staged, OutError) || !DeleteDirectory(Retired, OutError))
		{
			return false;
		}
		if (Files.FileExists(*Marker) && !Files.Delete(*Marker, false, true, true))
		{
			OutError = FString::Printf(TEXT("Could not remove %s."), *Marker);
			return false;
		}
		return true;
	}

	bool DoesDestinationExist(const FString& DestinationDir, const FString& DestinationActorsDir, const FString& DestinationObjectsDir)
	{
		IFileManager& Files = IFileManager::Get();
		return Files.DirectoryExists(*DestinationDir)
			|| Files.DirectoryExists(*DestinationActorsDir)
			|| Files.DirectoryExists(*DestinationObjectsDir);
	}

	bool CanWriteFile(const FString& Path, FString& OutError)
	{
		IFileManager& Files = IFileManager::Get();
		if (Files.FileExists(*Path) && Files.IsReadOnly(*Path))
		{
			OutError = FString::Printf(TEXT("%s is read-only. Check it out or make it writable before moving."), *Path);
			return false;
		}
		FString Dir = FPaths::GetPath(Path);
		while (!Dir.IsEmpty() && !Files.DirectoryExists(*Dir))
		{
			const FString Parent = FPaths::GetPath(Dir);
			if (Parent == Dir)
			{
				break;
			}
			Dir = Parent;
		}
		if (Dir.IsEmpty() || !Files.DirectoryExists(*Dir))
		{
			OutError = FString::Printf(TEXT("The folder for %s does not exist."), *Path);
			return false;
		}
		const FString Probe = Dir / (TEXT(".assetmover-writecheck-") + FGuid::NewGuid().ToString(EGuidFormats::Digits));
		if (!FFileHelper::SaveStringToFile(TEXT("ok"), *Probe, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			OutError = FString::Printf(TEXT("Cannot write to %s. Check permissions or source-control locks."), *Dir);
			return false;
		}
		Files.Delete(*Probe, false, true, true);
		return true;
	}

	FString CollapseDuplicateBackslashes(const FString& Path)
	{
		// Keep a leading "\\" (a UNC path); elsewhere "\\" becomes "\". Win32 does this itself, but not after a \\?\ prefix.
		FString Out;
		Out.Reserve(Path.Len());
		for (int32 Index = 0; Index < Path.Len(); ++Index)
		{
			if (Path[Index] == TEXT('\\') && Index >= 2 && Out.Len() > 0 && Out[Out.Len() - 1] == TEXT('\\'))
			{
				continue;
			}
			Out.AppendChar(Path[Index]);
		}
		return Out;
	}

	bool ReplaceFileAtomically(const FString& To, const FString& From)
	{
#if PLATFORM_WINDOWS
		auto LongPath = [](const FString& Filename)
		{
			FString Path = FPaths::ConvertRelativePathToFull(Filename);
			FPaths::MakePlatformFilename(Path);
			if (!Path.StartsWith(TEXT("\\\\?\\")))
			{
				Path = CollapseDuplicateBackslashes(Path);
			}
			if (Path.StartsWith(TEXT("\\\\?\\")))
			{
				return Path;
			}
			return Path.StartsWith(TEXT("\\\\")) ? TEXT("\\\\?\\UNC\\") + Path.Mid(2) : TEXT("\\\\?\\") + Path;
		};
		return MoveFileExW(*LongPath(From), *LongPath(To), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#elif PLATFORM_UNIX || PLATFORM_MAC
		auto SyncFd = [](int Fd) -> bool
		{
			for (;;)
			{
				if (fsync(Fd) == 0)
				{
					return true;
				}
				if (errno == EINTR)
				{
					continue;
				}
				// Some pseudo/network filesystems reject fsync on read-only fds or directories.
				return errno == EINVAL || errno == EROFS || errno == ENOTSUP || errno == EOPNOTSUPP || errno == EBADF;
			}
		};
		const FTCHARToUTF8 FromUtf8(*From);
		const FTCHARToUTF8 ToUtf8(*To);
		const int FileFd = open(FromUtf8.Get(), O_RDONLY);
		if (FileFd < 0)
		{
			return false;
		}
		const bool bFileSynced = SyncFd(FileFd);
		close(FileFd);
		if (!bFileSynced)
		{
			return false;
		}
		if (std::rename(FromUtf8.Get(), ToUtf8.Get()) != 0)
		{
			return false;
		}
		const FTCHARToUTF8 DirUtf8(*FPaths::GetPath(To));
		const int DirFd = open(DirUtf8.Get(), O_RDONLY);
		if (DirFd >= 0)
		{
			// The rename already succeeded; log if directory durability sync fails rather than reporting a false failure.
			if (!SyncFd(DirFd))
			{
				UE_LOG(LogAssetMover, Warning, TEXT("Directory fsync failed after replacing %s (errno %d)."), *To, errno);
			}
			close(DirFd);
		}
		return true;
#else
		return IFileManager::Get().Move(*To, *From, true);
#endif
	}

	bool WriteTextAtomically(const FString& Path, const FString& Text)
	{
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Path), true);
		const FString TempPath = Path + TEXT(".tmp-") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
		if (FFileHelper::SaveStringToFile(Text, *TempPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)
			&& ReplaceFileAtomically(Path, TempPath))
		{
			return true;
		}
		IFileManager::Get().Delete(*TempPath, false, true, true);
		return false;
	}

	bool DeleteDirectory(const FString& Directory, FString& OutError)
	{
		return DeleteDirectoryNoFollow(Directory, OutError);
	}

	bool DeleteDirectoryNoFollow(const FString& Directory, FString& OutError)
	{
#if PLATFORM_WINDOWS
		FString Clean = FPaths::ConvertRelativePathToFull(Directory);
		FPaths::NormalizeDirectoryName(Clean);
		if (Clean.Len() <= 3)
		{
			OutError = FString::Printf(TEXT("Could not delete %s."), *Directory);
			return false;
		}

		const FString WinPath = MakeWinLongPath(Clean);
		const DWORD Attrs = GetFileAttributesW(*WinPath);
		if (Attrs == INVALID_FILE_ATTRIBUTES)
		{
			const DWORD Err = GetLastError();
			if (Err == ERROR_FILE_NOT_FOUND || Err == ERROR_PATH_NOT_FOUND)
			{
				return true;
			}
			OutError = FString::Printf(TEXT("Could not inspect %s (error %lu)."), *Clean, Err);
			return false;
		}
		if (IsWinReparseLinkOrJunction(WinPath, Attrs))
		{
			const BOOL bRemoved = (Attrs & FILE_ATTRIBUTE_DIRECTORY) != 0
				? RemoveDirectoryW(*WinPath)
				: DeleteFileW(*WinPath);
			if (!bRemoved)
			{
				const DWORD Err = GetLastError();
				if (Err != ERROR_FILE_NOT_FOUND && Err != ERROR_PATH_NOT_FOUND)
				{
					OutError = FString::Printf(TEXT("Could not delete %s (error %lu)."), *Clean, Err);
					return false;
				}
			}
			return true;
		}
		if ((Attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
		{
			if ((Attrs & FILE_ATTRIBUTE_READONLY) != 0)
			{
				SetFileAttributesW(*WinPath, Attrs & ~FILE_ATTRIBUTE_READONLY);
			}
			if (!DeleteFileW(*WinPath))
			{
				const DWORD Err = GetLastError();
				if (Err != ERROR_FILE_NOT_FOUND && Err != ERROR_PATH_NOT_FOUND)
				{
					OutError = FString::Printf(TEXT("Could not delete %s (error %lu)."), *Clean, Err);
					return false;
				}
			}
			return true;
		}

		WIN32_FIND_DATAW FindData;
		const FString SearchPattern = WinPath + TEXT("\\*");
		HANDLE FindHandle = FindFirstFileW(*SearchPattern, &FindData);
		if (FindHandle == INVALID_HANDLE_VALUE)
		{
			const DWORD Err = GetLastError();
			if (Err == ERROR_PATH_NOT_FOUND)
			{
				return true;
			}
			if (Err != ERROR_FILE_NOT_FOUND)
			{
				OutError = FString::Printf(TEXT("Could not open %s (error %lu)."), *Clean, Err);
				return false;
			}
		}
		else
		{
			TArray<FString> ChildNames;
			do
			{
				if (FCString::Strcmp(FindData.cFileName, TEXT(".")) != 0
					&& FCString::Strcmp(FindData.cFileName, TEXT("..")) != 0)
				{
					ChildNames.Add(FindData.cFileName);
				}
			}
			while (FindNextFileW(FindHandle, &FindData));
			const DWORD IterErr = GetLastError();
			FindClose(FindHandle);
			if (IterErr != ERROR_NO_MORE_FILES)
			{
				OutError = FString::Printf(TEXT("Could not read %s (error %lu)."), *Clean, IterErr);
				return false;
			}
			for (const FString& ChildName : ChildNames)
			{
				if (!DeleteDirectoryNoFollow(Clean / ChildName, OutError))
				{
					return false;
				}
			}
		}

		if ((Attrs & FILE_ATTRIBUTE_READONLY) != 0)
		{
			SetFileAttributesW(*WinPath, Attrs & ~FILE_ATTRIBUTE_READONLY);
		}
		if (!RemoveDirectoryW(*WinPath))
		{
			const DWORD Err = GetLastError();
			if (Err != ERROR_FILE_NOT_FOUND && Err != ERROR_PATH_NOT_FOUND)
			{
				OutError = FString::Printf(TEXT("Could not delete %s (error %lu)."), *Clean, Err);
				return false;
			}
		}
		return true;
#elif PLATFORM_UNIX || PLATFORM_MAC
		FString Clean = Directory;
		FPaths::NormalizeDirectoryName(Clean);
		while (Clean.Len() > 1 && Clean.EndsWith(TEXT("/")))
		{
			Clean.LeftChopInline(1);
		}
		if (Clean.IsEmpty() || Clean == TEXT("/"))
		{
			OutError = FString::Printf(TEXT("Could not delete %s."), *Directory);
			return false;
		}
		const FTCHARToUTF8 PathUtf8(*Clean);
		struct stat Stat;
		if (lstat(PathUtf8.Get(), &Stat) != 0)
		{
			if (errno == ENOENT)
			{
				return true;
			}
			OutError = FString::Printf(TEXT("Could not inspect %s."), *Clean);
			return false;
		}
		if (S_ISLNK(Stat.st_mode) || !S_ISDIR(Stat.st_mode))
		{
			if (unlink(PathUtf8.Get()) != 0 && errno != ENOENT)
			{
				OutError = FString::Printf(TEXT("Could not delete %s."), *Clean);
				return false;
			}
			return true;
		}

		DIR* Dir = opendir(PathUtf8.Get());
		if (!Dir)
		{
			if (errno == ENOENT)
			{
				return true;
			}
			OutError = FString::Printf(TEXT("Could not open %s."), *Clean);
			return false;
		}
		TArray<FString> ChildNames;
		for (;;)
		{
			errno = 0;
			dirent* Entry = readdir(Dir);
			if (!Entry)
			{
				break;
			}
			if (FCStringAnsi::Strcmp(Entry->d_name, ".") == 0 || FCStringAnsi::Strcmp(Entry->d_name, "..") == 0)
			{
				continue;
			}
			ChildNames.Add(UTF8_TO_TCHAR(Entry->d_name));
		}
		const int ReadErr = errno;
		closedir(Dir);
		if (ReadErr != 0)
		{
			OutError = FString::Printf(TEXT("Could not read %s."), *Clean);
			return false;
		}
		for (const FString& ChildName : ChildNames)
		{
			const FString ChildPath = Clean / ChildName;
			const FTCHARToUTF8 ChildUtf8(*ChildPath);
			struct stat ChildStat;
			if (lstat(ChildUtf8.Get(), &ChildStat) != 0)
			{
				if (errno == ENOENT)
				{
					continue;
				}
				OutError = FString::Printf(TEXT("Could not inspect %s."), *ChildPath);
				return false;
			}
			if (!S_ISLNK(ChildStat.st_mode) && S_ISDIR(ChildStat.st_mode))
			{
				if (!DeleteDirectoryNoFollow(ChildPath, OutError))
				{
					return false;
				}
			}
			else if (unlink(ChildUtf8.Get()) != 0 && errno != ENOENT)
			{
				OutError = FString::Printf(TEXT("Could not delete %s."), *ChildPath);
				return false;
			}
		}
		if (rmdir(PathUtf8.Get()) != 0 && errno != ENOENT)
		{
			OutError = FString::Printf(TEXT("Could not delete %s."), *Clean);
			return false;
		}
		return true;
#else
		IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
		if (!PlatformFile.DirectoryExists(*Directory))
		{
			return true;
		}
		if (!PlatformFile.DeleteDirectoryRecursively(*Directory))
		{
			OutError = FString::Printf(TEXT("Could not delete %s."), *Directory);
			return false;
		}
		return true;
#endif
	}

	void PruneEmptyParents(const FString& Directory, const FString& StopAt)
	{
		auto RemoveEmptyDirectory = [](const FString& Path) -> bool
		{
			if (IsPathSymlinkOrReparsePoint(Path))
			{
				return false;
			}
#if PLATFORM_WINDOWS
			FString Clean = FPaths::ConvertRelativePathToFull(Path);
			FPaths::NormalizeDirectoryName(Clean);
			if (Clean.Len() <= 3)
			{
				return false;
			}
			return RemoveDirectoryW(*MakeWinLongPath(Clean)) != 0;
#elif PLATFORM_UNIX || PLATFORM_MAC
			FString Clean = Path;
			FPaths::NormalizeDirectoryName(Clean);
			while (Clean.Len() > 1 && Clean.EndsWith(TEXT("/")))
			{
				Clean.LeftChopInline(1);
			}
			if (Clean.IsEmpty() || Clean == TEXT("/"))
			{
				return false;
			}
			return rmdir(TCHAR_TO_UTF8(*Clean)) == 0;
#else
			return FPlatformFileManager::Get().GetPlatformFile().DeleteDirectory(*Path);
#endif
		};

		FString Current = FPaths::GetPath(Directory);
		const FString Stop = FPaths::ConvertRelativePathToFull(StopAt);
		while (!Current.IsEmpty() && Current.StartsWith(Stop) && !FPaths::IsSamePath(Current, Stop))
		{
			if (DirectoryHasFiles(Current) || !RemoveEmptyDirectory(Current))
			{
				break;
			}
			Current = FPaths::GetPath(Current);
		}
	}

	int32 CountTextOccurrences(const TArray<uint8>& Bytes, const FString& Needle)
	{
		return FTextSearch(Needle).Count(Bytes);
	}

#if PLATFORM_MAC
	namespace
	{
		/** The process's command line, or empty when it cannot be read. */
		FString GetProcessCommandLine(uint32 ProcessId)
		{
			int Mib[3] = { CTL_KERN, KERN_PROCARGS2, static_cast<int>(ProcessId) };
			size_t Size = 0;
			if (sysctl(Mib, 3, nullptr, &Size, nullptr, 0) != 0 || Size <= sizeof(int))
			{
				return FString();
			}
			TArray<uint8> Bytes;
			Bytes.SetNumZeroed(static_cast<int32>(Size) + 1);
			if (sysctl(Mib, 3, Bytes.GetData(), &Size, nullptr, 0) != 0)
			{
				return FString();
			}
			// argc, then the executable path and the arguments, separated by zero bytes.
			for (size_t Index = sizeof(int); Index < Size; ++Index)
			{
				Bytes[Index] = Bytes[Index] == 0 ? ' ' : Bytes[Index];
			}
			return UTF8_TO_TCHAR(reinterpret_cast<const ANSICHAR*>(Bytes.GetData() + sizeof(int)));
		}
	}
#endif

	FTextSearch::FTextSearch(const FString& Needle)
	{
		const FTCHARToUTF8 Narrow(*Needle);
		Utf8.Append(reinterpret_cast<const uint8*>(Narrow.Get()), Narrow.Length());
		const FTCHARToUTF16 Wide(*Needle);
		for (int32 Index = 0; Index < Wide.Length(); ++Index)
		{
			const uint16 Char = Wide.Get()[Index];
			Utf16.Add(static_cast<uint8>(Char));
			Utf16.Add(static_cast<uint8>(Char >> 8));
		}
	}

	int32 FTextSearch::Count(const TArray<uint8>& Bytes) const
	{
		return CountBytes(Bytes, Utf8) + CountBytes(Bytes, Utf16);
	}

	bool FTextSearch::SearchFile(const FString& Filename, bool& bFound) const
	{
		bFound = false;
		TUniquePtr<FArchive> Reader(IFileManager::Get().CreateFileReader(*Filename, FILEREAD_Silent));
		if (!Reader || Reader->TotalSize() < 0)
		{
			return false;
		}
		constexpr int32 BlockBytes = 1024 * 1024;
		const int32 Overlap = FMath::Max(0, FMath::Max(Utf8.Num(), Utf16.Num()) - 1);
		TArray<uint8> Buffer;
		Buffer.Reserve(BlockBytes + Overlap);
		int32 Retained = 0;
		while (Reader->Tell() < Reader->TotalSize())
		{
			const int32 Count = static_cast<int32>(FMath::Min<int64>(BlockBytes, Reader->TotalSize() - Reader->Tell()));
			Buffer.SetNumUninitialized(Retained + Count, EAllowShrinking::No);
			Reader->Serialize(Buffer.GetData() + Retained, Count);
			if (Reader->IsError())
			{
				return false;
			}
			if (CountBytes(Buffer, Utf8, true) || CountBytes(Buffer, Utf16, true))
			{
				bFound = true;
				return true;
			}
			Retained = FMath::Min(Buffer.Num(), Overlap);
			FMemory::Memmove(Buffer.GetData(), Buffer.GetData() + Buffer.Num() - Retained, Retained);
		}
		return true;
	}

	bool RecordActiveChild(const FString& JobDir, uint32 ProcessId, const FString& ExecutableName, const FString& Label)
	{
		if (JobDir.IsEmpty() || ProcessId == 0)
		{
			return false;
		}
		const FString PidFile = JobDir / TEXT("active-children") / FString::Printf(TEXT("%u.pid"), ProcessId);
		return WriteTextAtomically(PidFile, FString::Printf(TEXT("%u\n%s\n%s\n"), ProcessId, *ExecutableName, *Label));
	}

	void ClearActiveChild(const FString& JobDir, uint32 ProcessId)
	{
		if (JobDir.IsEmpty() || ProcessId == 0)
		{
			return;
		}
		const FString PidFile = JobDir / TEXT("active-children") / FString::Printf(TEXT("%u.pid"), ProcessId);
		IFileManager::Get().Delete(*PidFile, false, true, true);
	}

	bool HasAnyRunningJobChild(FString* OutActiveChildInfo, bool bCleanupStale)
	{
		const uint32 ThisProcessId = FPlatformProcess::GetCurrentProcessId();
		IFileManager& Files = IFileManager::Get();
		auto IsAliveMoverChild = [&](uint32 Pid, const FString& ExpectedExe) -> bool
		{
			if (Pid == 0 || Pid == ThisProcessId)
			{
				return false;
			}
			if (GetProcessState(Pid) != EProcessState::Running)
			{
				return false;
			}
#if PLATFORM_WINDOWS
			FPlatformProcess::FProcEnumerator Processes;
			while (Processes.MoveNext())
			{
				const FPlatformProcess::FProcEnumInfo Info = Processes.GetCurrent();
				if (Info.GetPID() == Pid)
				{
					const FString Name = Info.GetName();
					if (!ExpectedExe.IsEmpty())
					{
						return Name.Equals(ExpectedExe, ESearchCase::IgnoreCase);
					}
					return Name.Equals(TEXT("UnrealEditor-Cmd.exe"), ESearchCase::IgnoreCase);
				}
			}
			return false;
#elif PLATFORM_LINUX
			const FString CmdlinePath = FString::Printf(TEXT("/proc/%u/cmdline"), Pid);
			errno = 0;
			std::FILE* File = std::fopen(TCHAR_TO_UTF8(*CmdlinePath), "rb");
			if (!File)
			{
				return errno == EACCES || errno == EPERM;
			}
			TArray<ANSICHAR> Bytes;
			Bytes.SetNumUninitialized(65536);
			errno = 0;
			const int32 Size = static_cast<int32>(std::fread(Bytes.GetData(), 1, Bytes.Num() - 1, File));
			const int ReadErr = std::ferror(File) ? errno : 0;
			std::fclose(File);
			if (ReadErr == EACCES || ReadErr == EPERM)
			{
				return true;
			}
			Bytes[Size] = '\0';
			for (int32 Index = 0; Index < Size; Index += FCStringAnsi::Strlen(&Bytes[Index]) + 1)
			{
				const FString Arg = UTF8_TO_TCHAR(&Bytes[Index]);
				if (Arg == TEXT("-AssetMoverChild") || Arg.StartsWith(TEXT("-Worker=")))
				{
					return true;
				}
			}
			return false;
#elif PLATFORM_MAC
			const FString CmdLine = GetProcessCommandLine(Pid);
			return CmdLine.Contains(TEXT("-AssetMoverChild"), ESearchCase::IgnoreCase)
				|| CmdLine.Contains(TEXT("-Worker="), ESearchCase::IgnoreCase);
#else
			return true;
#endif
		};

		for (const FString& JobId : ListJobIds())
		{
			const FString ActiveDir = GetJobDirectory(JobId) / TEXT("active-children");
			if (!Files.DirectoryExists(*ActiveDir))
			{
				continue;
			}
			TArray<FString> PidFiles;
			Files.FindFiles(PidFiles, *(ActiveDir / TEXT("*.pid")), true, false);
			for (const FString& Filename : PidFiles)
			{
				const FString Stem = FPaths::GetBaseFilename(Filename);
				const uint64 Parsed = FCString::Strtoui64(*Stem, nullptr, 10);
				TArray<FString> MetaLines;
				FFileHelper::LoadFileToStringArray(MetaLines, *(ActiveDir / Filename));
				const FString ExpectedExe = MetaLines.Num() >= 2 ? MetaLines[1].TrimStartAndEnd() : FString();
				const FString Label = MetaLines.Num() >= 3 ? MetaLines[2].TrimStartAndEnd() : FString();
				if (Parsed > 0 && Parsed <= MAX_uint32 && IsAliveMoverChild(static_cast<uint32>(Parsed), ExpectedExe))
				{
					if (OutActiveChildInfo)
					{
						*OutActiveChildInfo = FString::Printf(TEXT("job %s, pid %llu%s"), *JobId, Parsed,
							Label.IsEmpty() ? TEXT("") : *FString::Printf(TEXT(" (%s)"), *Label));
					}
					return true;
				}
				if (bCleanupStale)
				{
					Files.Delete(*(ActiveDir / Filename), false, true, true);
				}
			}
		}
		return false;
	}

	bool CheckLiveRedirectsConflict(const TArray<FRedirectPair>& Redirects, FString& OutError)
	{
		for (const FRedirectPair& Pair : Redirects)
		{
			const FString OldProbe = Pair.OldRoot + TEXT("/_AssetMoverProbe");
			const FString NewProbe = Pair.NewRoot + TEXT("/_AssetMoverProbe");

			const FCoreRedirectObjectName OldRedirected = FCoreRedirects::GetRedirectedName(
				ECoreRedirectFlags::Type_Package, FCoreRedirectObjectName(NAME_None, NAME_None, FName(*OldProbe)));
			const FString OldTarget = OldRedirected.PackageName.IsNone() ? OldProbe : OldRedirected.PackageName.ToString();
			if (!OldTarget.Equals(OldProbe, ESearchCase::IgnoreCase) && !OldTarget.Equals(NewProbe, ESearchCase::IgnoreCase))
			{
				OutError = FString::Printf(TEXT("%s already redirects to %s in the active engine configuration."), *Pair.OldRoot, *OldTarget);
				return false;
			}

			// Check reverse redirects from any active config (DefaultGame.ini, plugin inis, etc.) that point into OldRoot.
			TArray<FCoreRedirectObjectName> PreviousNames;
			FCoreRedirects::FindPreviousNames(ECoreRedirectFlags::Type_Package,
				FCoreRedirectObjectName(NAME_None, NAME_None, FName(*OldProbe)), PreviousNames);
			for (const FCoreRedirectObjectName& Previous : PreviousNames)
			{
				const FString PrevPkg = Previous.PackageName.IsNone() ? FString() : Previous.PackageName.ToString();
				if (!PrevPkg.IsEmpty() && !PrevPkg.Equals(OldProbe, ESearchCase::IgnoreCase))
				{
					OutError = FString::Printf(TEXT("%s already redirects into %s in the active engine configuration. Unreal follows only one redirect, so moving %s would break references that still use %s."),
						*PrevPkg, *Pair.OldRoot, *Pair.OldRoot, *PrevPkg);
					return false;
				}
			}

			const FCoreRedirectObjectName NewRedirected = FCoreRedirects::GetRedirectedName(
				ECoreRedirectFlags::Type_Package, FCoreRedirectObjectName(NAME_None, NAME_None, FName(*NewProbe)));
			const FString NewTarget = NewRedirected.PackageName.IsNone() ? NewProbe : NewRedirected.PackageName.ToString();
			if (!NewTarget.Equals(NewProbe, ESearchCase::IgnoreCase))
			{
				OutError = FString::Printf(TEXT("The destination %s is redirected to %s in the active engine configuration. Anything saved there would be unreachable."), *Pair.NewRoot, *NewTarget);
				return false;
			}
		}
		return true;
	}

	bool CheckLiveRedirectsForPackages(const TArray<FString>& SourcePackages, const FString& SourceRoot, const FString& DestinationRoot, FString& OutError)
	{
		for (const FString& PackageName : SourcePackages)
		{
			const FString DestPackageName = RemapPackageName(PackageName, SourceRoot, DestinationRoot);
			const FCoreRedirectObjectName Forward = FCoreRedirects::GetRedirectedName(
				ECoreRedirectFlags::Type_Package, FCoreRedirectObjectName(NAME_None, NAME_None, FName(*PackageName)));
			const FString ForwardTarget = Forward.PackageName.IsNone() ? PackageName : Forward.PackageName.ToString();
			if (!ForwardTarget.Equals(PackageName, ESearchCase::IgnoreCase)
				&& (DestPackageName.IsEmpty() || !ForwardTarget.Equals(DestPackageName, ESearchCase::IgnoreCase)))
			{
				OutError = FString::Printf(TEXT("%s already redirects to %s in the active engine configuration."), *PackageName, *ForwardTarget);
				return false;
			}

			TArray<FCoreRedirectObjectName> PreviousNames;
			FCoreRedirects::FindPreviousNames(ECoreRedirectFlags::Type_Package,
				FCoreRedirectObjectName(NAME_None, NAME_None, FName(*PackageName)), PreviousNames);
			for (const FCoreRedirectObjectName& Previous : PreviousNames)
			{
				const FString PrevPkg = Previous.PackageName.IsNone() ? FString() : Previous.PackageName.ToString();
				if (!PrevPkg.IsEmpty() && !PrevPkg.Equals(PackageName, ESearchCase::IgnoreCase))
				{
					OutError = FString::Printf(TEXT("%s already redirects to %s in the active engine configuration. Unreal follows only one redirect, so moving %s would break references that still use %s."),
						*PrevPkg, *PackageName, *PackageName, *PrevPkg);
					return false;
				}
			}

			if (!DestPackageName.IsEmpty())
			{
				const FCoreRedirectObjectName DestForward = FCoreRedirects::GetRedirectedName(
					ECoreRedirectFlags::Type_Package, FCoreRedirectObjectName(NAME_None, NAME_None, FName(*DestPackageName)));
				const FString DestTarget = DestForward.PackageName.IsNone() ? DestPackageName : DestForward.PackageName.ToString();
				if (!DestTarget.Equals(DestPackageName, ESearchCase::IgnoreCase))
				{
					OutError = FString::Printf(TEXT("The destination %s is redirected to %s in the active engine configuration. Anything saved there would be unreachable."), *DestPackageName, *DestTarget);
					return false;
				}
			}
		}
		return true;
	}

	bool FindDefaultEngineIniOverride(const FString& CommandLine, const FString& EnvCmdLineArgs, const FString& DefaultEngineIniPath, FString& OutSwitch)
	{
		OutSwitch.Reset();
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		// Compared as written, without resolving links: the redirects are written by replacing the file at DefaultEngineIniPath, which
		// turns a linked DefaultEngine.ini into a plain file, so a value naming the link's target would load a file without them.
		auto LiteralFullPath = [](const FString& InPath)
		{
			FString Full = FPaths::ConvertRelativePathToFull(InPath);
			FPaths::NormalizeFilename(Full);
			FPaths::CollapseRelativeDirectories(Full);
			return Full;
		};
		const FString DefaultLiteral = DefaultEngineIniPath.IsEmpty() ? FString() : LiteralFullPath(DefaultEngineIniPath);
		struct FSource
		{
			const FString* Text;
			const TCHAR* Where;
		};
		const FSource Sources[] =
		{
			{ &CommandLine, TEXT("the command line") },
			{ &EnvCmdLineArgs, TEXT("the UE-CmdLineArgs environment variable") },
		};
		for (const FSource& Source : Sources)
		{
			// ConfigContext's ConditionalOverrideIniFilename: FParse::Value(CommandLine, "DEF<Base>INI=") replaces the ProjectDefault
			// layer (Config/Default<Base>.ini, the only layer with AllowCommandLineOverride). Matched the same way here: any case, after
			// a character that is not a letter or digit, outside quotes; the first match is the one the engine uses.
			FString Value;
			if (Source.Text->IsEmpty() || !FParse::Value(**Source.Text, TEXT("DEFENGINEINI="), Value))
			{
				continue;
			}
			// A value naming DefaultEngine.ini itself changes nothing. The engine resolves a relative value against its working
			// directory, which is the binaries folder (FPaths::ConvertRelativePathToFull's base).
			if (!Value.IsEmpty() && !DefaultLiteral.IsEmpty() && LiteralFullPath(Value).Equals(DefaultLiteral, Case))
			{
				continue;
			}
			// The same file reached through a linked parent folder is still the file the redirects are written to: only a link at
			// DefaultEngine.ini itself is replaced by the write.
			if (!Value.IsEmpty() && !DefaultLiteral.IsEmpty() && !IsPathSymlinkOrReparsePoint(DefaultLiteral)
				&& CanonicalProjectPath(LiteralFullPath(Value)).Equals(CanonicalProjectPath(DefaultLiteral), Case))
			{
				continue;
			}
			OutSwitch = FString::Printf(TEXT("-DefEngineIni=%s (from %s)"), *Value, Source.Where);
			return true;
		}
		return false;
	}

	bool CheckEngineConfigLayersForRedirectClears(const TArray<FRedirectPair>& Redirects, FString& OutError)
	{
		return CheckEngineConfigLayersForRedirectClears(Redirects, OutError, IsRunningCommandlet());
	}

	bool CheckEngineConfigLayersForRedirectClears(const TArray<FRedirectPair>& Redirects, FString& OutError, bool bIncludeProcessCommandLine)
	{
		const FString DefaultEngineCanonical = CanonicalProjectPath(GetDefaultEngineIniPath());
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;

		// The redirects go into Config/DefaultEngine.ini. With -DefEngineIni= Unreal loads another file in its place, so they would
		// never be loaded; the switch in UE-CmdLineArgs also reaches the editor relaunched after the move.
		{
			FString OverrideSwitch;
			if (FindDefaultEngineIniOverride(FCommandLine::Get(), FPlatformMisc::GetEnvironmentVariable(TEXT("UE-CmdLineArgs")), GetDefaultEngineIniPath(), OverrideSwitch))
			{
				OutError = FString::Printf(TEXT("%s makes Unreal load another file instead of %s, so the redirects this move writes there would never be loaded and references to the moved assets would break. Start the editor without -DefEngineIni (and remove it from UE-CmdLineArgs) before moving."),
					*OverrideSwitch, *GetDefaultEngineIniPath());
				return false;
			}
		}

		// A '-PackageRedirects' line in a later layer removes the first entry whose stored value is exactly its own (letter case
		// included). The entries this move depends on are the lines it writes and any line already in DefaultEngine.ini that may
		// stand in for one (it names the same folders), so a removal matters only when its value is exactly one of those.
		TArray<FString> ProtectedValues;
		{
			FString Generated = TEXT("[CoreRedirects]\n");
			for (const FRedirectPair& Pair : Redirects)
			{
				Generated += MakeRedirectLine(Pair.OldRoot, Pair.NewRoot) + TEXT("\n");
			}
			ProtectedValues = ReadPackageRedirectValues(Generated);
			FString DefaultText;
			if (FPaths::FileExists(GetDefaultEngineIniPath()))
			{
				if (!FFileHelper::LoadFileToString(DefaultText, *GetDefaultEngineIniPath()))
				{
					OutError = FString::Printf(TEXT("Could not read %s to verify redirects."), *GetDefaultEngineIniPath());
					return false;
				}
				for (const FString& Value : ReadPackageRedirectValues(DefaultText))
				{
					const FString OldName = ReadRedirectFieldLoose(Value, TEXT("OldName"));
					const FString OldNameRoot = NormalizeContentPath(OldName.EndsWith(TEXT("...")) ? OldName.LeftChop(3) : OldName);
					const FString NewName = NormalizeContentPath(ReadRedirectFieldLoose(Value, TEXT("NewName")));
					for (const FRedirectPair& Pair : Redirects)
					{
						if (OldNameRoot.Equals(NormalizeContentPath(Pair.OldRoot), ESearchCase::IgnoreCase)
							&& NewName.Equals(NormalizeContentPath(Pair.NewRoot), ESearchCase::IgnoreCase))
						{
							ProtectedValues.Add(Value);
							break;
						}
					}
				}
			}
		}

		auto MatchesRemovedRedirect = [&ProtectedValues](const FString& Value) -> bool
		{
			return ProtectedValues.ContainsByPredicate([&Value](const FString& Protected) { return Protected.Equals(Value, ESearchCase::CaseSensitive); });
		};

		TArray<FString> OverrideFiles;
		auto AddCandidate = [&](const FString& CandidatePath)
		{
			if (CandidatePath.IsEmpty() || !FPaths::FileExists(CandidatePath))
			{
				return;
			}
			const FString Canon = CanonicalProjectPath(CandidatePath);
			if (Canon.Equals(DefaultEngineCanonical, Case))
			{
				return;
			}
			if (!OverrideFiles.ContainsByPredicate([&Canon, Case](const FString& Existing) { return Existing.Equals(Canon, Case); }))
			{
				OverrideFiles.Add(Canon);
			}
		};

		auto CheckCommandStream = [&](const FConfigCommandStream& Stream, const FString& Label) -> bool
		{
			if (!Stream.Filename.IsEmpty() && FPaths::FileExists(Stream.Filename))
			{
				AddCandidate(Stream.Filename);
			}
			for (const TPair<FString, FConfigCommandStreamSection>& SectionPair : Stream)
			{
				if (!SectionPair.Key.Equals(TEXT("CoreRedirects"), ESearchCase::IgnoreCase))
				{
					continue;
				}
				const FConfigCommandStreamSection& Section = SectionPair.Value;
				static const FName PackageRedirectsKey(TEXT("PackageRedirects"));
				for (auto It = Section.CreateConstKeyIterator(PackageRedirectsKey); It; ++It)
				{
					const FConfigValue& Val = It.Value();
					if (Val.ValueType == FConfigValue::EValueType::Clear
						|| Val.ValueType == FConfigValue::EValueType::InitializeToEmpty)
					{
						OutError = FString::Printf(TEXT("%s clears PackageRedirects in [CoreRedirects] after DefaultEngine.ini, which would erase this move's redirects. Remove that clear before moving."), *Label);
						return false;
					}
					if (Val.ValueType == FConfigValue::EValueType::Remove)
					{
						if (MatchesRemovedRedirect(Val.GetSavedValue()))
						{
							OutError = FString::Printf(TEXT("%s removes one of this move's PackageRedirects entries after DefaultEngine.ini. Remove that line before moving."), *Label);
							return false;
						}
					}
					if (Val.ValueType == FConfigValue::EValueType::Set)
					{
						OutError = FString::Printf(TEXT("%s assigns PackageRedirects in [CoreRedirects] with a bare '=' after DefaultEngine.ini, which replaces an existing entry and could overwrite this move's redirects. Use '+PackageRedirects' or remove the line before moving."), *Label);
						return false;
					}
					if (Stream.bIsSavedConfigFile)
					{
						OutError = FString::Printf(TEXT("%s overrides PackageRedirects in [CoreRedirects] after DefaultEngine.ini, which would replace this move's redirects. Remove PackageRedirects from %s before moving."), *Label, *Label);
						return false;
					}
				}
			}
			return true;
		};

		FString SavedIniCanonical;
		if (GConfig)
		{
			if (const FConfigBranch* EngineBranch = GConfig->FindBranch(FName(TEXT("Engine")), GEngineIni))
			{
				int32 DefaultLayerKey = INDEX_NONE;
				for (const TPair<int32, FUtf8String>& Layer : EngineBranch->Hierarchy)
				{
					const FString LayerPath = FString(Layer.Value);
					if (CanonicalProjectPath(LayerPath).Equals(DefaultEngineCanonical, Case))
					{
						DefaultLayerKey = Layer.Key;
						break;
					}
				}
				const FString EngineConfigCanonical = CanonicalProjectPath(FPaths::EngineConfigDir());
				for (const TPair<int32, FUtf8String>& Layer : EngineBranch->Hierarchy)
				{
					const FString LayerPath = FString(Layer.Value);
					if (DefaultLayerKey != INDEX_NONE)
					{
						if (Layer.Key > DefaultLayerKey)
						{
							AddCandidate(LayerPath);
						}
					}
					else
					{
						const FString LayerCanonical = CanonicalProjectPath(LayerPath);
						if (!LayerCanonical.Equals(EngineConfigCanonical, Case) && !FPaths::IsUnderDirectory(LayerCanonical, EngineConfigCanonical))
						{
							AddCandidate(LayerPath);
						}
					}
				}

				for (const FConfigCommandStream* DynamicStream : EngineBranch->DynamicLayers)
				{
					if (!DynamicStream)
					{
						continue;
					}
					const FString DynamicLabel = !DynamicStream->Filename.IsEmpty()
						? DynamicStream->Filename
						: (!DynamicStream->Tag.IsNone()
							? FString::Printf(TEXT("plugin '%s' Engine config"), *DynamicStream->Tag.ToString())
							: FString(TEXT("dynamic Engine config layer")));
					if (!CheckCommandStream(*DynamicStream, DynamicLabel))
					{
						return false;
					}
				}

				if (!EngineBranch->IniPath.IsEmpty() && FPaths::FileExists(EngineBranch->IniPath))
				{
					SavedIniCanonical = CanonicalProjectPath(EngineBranch->IniPath);
					AddCandidate(EngineBranch->IniPath);
				}
				const FString SavedLabel = !EngineBranch->SavedLayer.Filename.IsEmpty()
					? EngineBranch->SavedLayer.Filename
					: (!EngineBranch->IniPath.IsEmpty() ? EngineBranch->IniPath : FString(TEXT("Saved Engine.ini")));
				if (!CheckCommandStream(EngineBranch->SavedLayer, SavedLabel))
				{
					return false;
				}
				if (!CheckCommandStream(EngineBranch->CommandLineOverrides, TEXT("command-line -ini:Engine override")))
				{
					return false;
				}
			}
		}

		// FCoreRedirects::ReadRedirectsFromIni removes [CoreRedirects] from every layer of the Engine branch once it has read it,
		// including the command-line overrides, so the branch above no longer shows a -ini:Engine:[CoreRedirects]:... switch. Parse
		// this process's command line again the way the engine does (it includes the UE-CmdLineArgs this process started with).
		{
			// By default only in a commandlet: the editor starts the move with a fresh command line (LaunchRun) and reopens with only
			// the project, so a switch on the editor's own command line reaches no process that depends on the redirects. Its
			// UE-CmdLineArgs does, and is checked below and again by the commandlet, whose command line includes it.
			if (bIncludeProcessCommandLine)
			{
				FConfigCommandStream CommandLineStream;
				FConfigFile::OverrideFromCommandline(&CommandLineStream, TEXT("Engine"));
				if (!CheckCommandStream(CommandLineStream, TEXT("command-line -ini:Engine override")))
				{
					return false;
				}
			}
			// UE-CmdLineArgs as it is now reaches the workers and the relaunched editor. When it differs from what this process
			// started with and sets anything in [CoreRedirects] through -ini:Engine, it cannot be parsed here the engine's way, so
			// refuse rather than guess.
			// LaunchEngineLoop appends the variable with its leading whitespace trimmed.
			const FString EnvCmdLineArgs = FPlatformMisc::GetEnvironmentVariable(TEXT("UE-CmdLineArgs")).TrimStartAndEnd();
			if (!EnvCmdLineArgs.IsEmpty() && !FCString::Strifind(FCommandLine::Get(), *EnvCmdLineArgs)
				&& FCString::Strifind(*EnvCmdLineArgs, TEXT("-ini:Engine:")) && FCString::Strifind(*EnvCmdLineArgs, TEXT("CoreRedirects")))
			{
				OutError = TEXT("The UE-CmdLineArgs environment variable sets [CoreRedirects] through -ini:Engine:, which would reach the workers and the reopened editor and may erase this move's redirects. Remove it before moving.");
				return false;
			}
		}

		for (const FString& OverrideFile : OverrideFiles)
		{
			FString Text;
			if (!FFileHelper::LoadFileToString(Text, *OverrideFile))
			{
				OutError = FString::Printf(TEXT("Could not read Engine configuration layer %s to verify redirects."), *OverrideFile);
				return false;
			}
			const bool bIsSavedIni = !SavedIniCanonical.IsEmpty() && OverrideFile.Equals(SavedIniCanonical, Case);
			// Removals are read with Unreal's own parser, which joins a value split over several lines.
			for (const FString& Removed : ReadPackageRedirectRemovals(Text))
			{
				if (MatchesRemovedRedirect(Removed))
				{
					OutError = FString::Printf(TEXT("%s removes one of this move's PackageRedirects entries after DefaultEngine.ini. Remove that line before moving."), *OverrideFile);
					return false;
				}
			}
			TArray<FString> Lines;
			Text.ParseIntoArray(Lines, TEXT("\n"), false);
			bool bInCoreRedirects = false;
			for (const FString& RawLine : Lines)
			{
				const FString Trimmed = RawLine.TrimStartAndEnd();
				if (Trimmed.StartsWith(TEXT("[")))
				{
					bInCoreRedirects = IsCoreRedirectsSectionHeader(Trimmed);
					continue;
				}
				if (!bInCoreRedirects)
				{
					continue;
				}
				TCHAR Prefix = TEXT('\0');
				FString Value;
				if (!ParsePackageRedirectLine(Trimmed, Prefix, &Value))
				{
					continue;
				}
				if (Prefix == TEXT('!') || Prefix == TEXT('^'))
				{
					OutError = FString::Printf(TEXT("%s clears PackageRedirects in [CoreRedirects] after DefaultEngine.ini, which would erase this move's redirects. Remove that clear before moving."), *OverrideFile);
					return false;
				}
				if (Prefix == TEXT('\0'))
				{
					OutError = FString::Printf(TEXT("%s assigns PackageRedirects in [CoreRedirects] with a bare '=' after DefaultEngine.ini, which replaces an existing entry and could overwrite this move's redirects. Use '+PackageRedirects' or remove the line before moving."), *OverrideFile);
					return false;
				}
				if (bIsSavedIni)
				{
					OutError = FString::Printf(TEXT("%s overrides PackageRedirects in [CoreRedirects] after DefaultEngine.ini, which would replace this move's redirects. Remove PackageRedirects from %s before moving."), *OverrideFile, *OverrideFile);
					return false;
				}
			}
		}
		return true;
	}

	bool IsPathUnderCurrentBackupRoot(const FString& BackupDir)
	{
		if (BackupDir.IsEmpty())
		{
			return false;
		}
		const FString BackupRoot = CanonicalProjectPath(GetDefault<UAssetMoverSettings>()->GetBackupDirectory());
		const FString CanonicalBackup = CanonicalProjectPath(BackupDir);
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		return !CanonicalBackup.Equals(BackupRoot, Case) && FPaths::IsUnderDirectory(CanonicalBackup, BackupRoot);
	}

	bool IsPathUnderCurrentProjectDir(const FString& Path)
	{
		if (Path.IsEmpty())
		{
			return false;
		}
		// Check both lexical (non-symlink-resolved) and canonical strict containment so a symlinked Saved/AssetMover/Backups
		// cannot make another project's backup path appear to belong to this project, and the Backups root itself is never matched.
		FString LexicalRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Backups"));
		FString LexicalPath = FPaths::ConvertRelativePathToFull(Path);
		FPaths::NormalizeDirectoryName(LexicalRoot);
		FPaths::NormalizeDirectoryName(LexicalPath);
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		if (LexicalPath.Equals(LexicalRoot, Case) || !FPaths::IsUnderDirectory(LexicalPath, LexicalRoot))
		{
			return false;
		}
		const FString CanonicalProjectDir = CanonicalProjectPath(FPaths::ProjectDir());
		const FString CanonicalRoot = CanonicalProjectPath(LexicalRoot);
		if (CanonicalRoot.Equals(CanonicalProjectDir, Case) || !FPaths::IsUnderDirectory(CanonicalRoot, CanonicalProjectDir))
		{
			return false;
		}
		const FString CanonicalPath = CanonicalProjectPath(LexicalPath);
		return !CanonicalPath.Equals(CanonicalRoot, Case) && FPaths::IsUnderDirectory(CanonicalPath, CanonicalRoot);
	}

	bool CheckBackupOwnerMarker(const FString& BackupDir, const FString& JobId, FString& OutReason)
	{
		// The folder's owner marker (written by ClaimBackupFolder) says who uses the folder now. A shared backup directory can hold a
		// folder that another project's job with the same id claimed after this job's own backup was deleted; the report and the
		// location still match then, but the files are that job's rollback copy.
		const FString Marker = BackupDir / TEXT("asset-mover-backup.txt");
		if (!FPaths::FileExists(Marker))
		{
			return true;
		}
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		FString MarkerText;
		TArray<FString> Lines;
		if (FFileHelper::LoadFileToString(MarkerText, *Marker))
		{
			MarkerText.ParseIntoArrayLines(Lines);
		}
		if (Lines.Num() < 2 || Lines[0].TrimStartAndEnd().IsEmpty() || Lines[1].TrimStartAndEnd().IsEmpty())
		{
			OutReason = FString::Printf(TEXT("The owner marker %s cannot be read, so this backup may belong to another job or project. Check the folder by hand."), *Marker);
			return false;
		}
		const FString MarkerJob = Lines[0].TrimStartAndEnd();
		const FString MarkerProject = Lines[1].TrimStartAndEnd();
		if (!MarkerJob.Equals(JobId, Case) || !MarkerProject.Equals(CanonicalProjectPath(GetProjectFileFull()), Case))
		{
			OutReason = FString::Printf(TEXT("The backup folder %s now belongs to another job or project (job %s of %s, according to %s), so it is not this move's backup."),
				*BackupDir, *MarkerJob, *MarkerProject, *Marker);
			return false;
		}
		return true;
	}

	bool FindContentRootNesting(const FString& Directory, FString& OutContentRoot)
	{
		TArray<FString> Roots;
		Roots.Add(FPaths::ProjectContentDir());
		TArray<FString> MountPoints;
		FPackageName::QueryRootContentPaths(MountPoints);
		for (const FString& MountPoint : MountPoints)
		{
			FString Dir;
			if (FPackageName::TryConvertLongPackageNameToFilename(MountPoint, Dir))
			{
				Roots.Add(Dir);
			}
		}
		for (const TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetDiscoveredPlugins())
		{
			if (Plugin->CanContainContent())
			{
				Roots.Add(Plugin->GetContentDir());
			}
		}
		for (const FString& Root : Roots)
		{
			if (!Root.IsEmpty() && DiskDirectoriesNest(Directory, Root))
			{
				OutContentRoot = CanonicalProjectPath(Root);
				return true;
			}
		}
		return false;
	}

	bool IsBackupOwnedByCurrentProject(const FAssetMoverReport& Report, FString& OutReason)
	{
		if (Report.BackupDir.IsEmpty())
		{
			OutReason = TEXT("This move has no recorded backup folder.");
			return false;
		}
		const FString CurrentProject = CanonicalProjectPath(GetProjectFileFull());
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		if (!CheckBackupOwnerMarker(Report.BackupDir, Report.Job.JobId, OutReason))
		{
			return false;
		}
		// Deleting follows links in the folders above the backup: a backup root pointed at content since the backup was made would
		// make Cleanup delete live assets that happen to share the job's name.
		FString ContentRoot;
		if (FindContentRootNesting(Report.BackupDir, ContentRoot))
		{
			OutReason = FString::Printf(TEXT("The backup folder %s is now inside or around the content folder %s (was a backup folder link pointed elsewhere?), so it was not deleted. Check it by hand."),
				*Report.BackupDir, *ContentRoot);
			return false;
		}
		if (!Report.ProjectFile.IsEmpty())
		{
			if (!CanonicalProjectPath(Report.ProjectFile).Equals(CurrentProject, Case))
			{
				OutReason = FString::Printf(TEXT("This backup belongs to another project (%s). Delete it from that project instead."), *Report.ProjectFile);
				return false;
			}
			if (!IsPathUnderCurrentBackupRoot(Report.BackupDir) && !IsPathUnderCurrentProjectDir(Report.BackupDir))
			{
				const FString BackupRoot = CanonicalProjectPath(GetDefault<UAssetMoverSettings>()->GetBackupDirectory());
				OutReason = FString::Printf(TEXT("This backup (%s) is outside this project's backup folders (%s). Delete it manually if you are sure."), *Report.BackupDir, *BackupRoot);
				return false;
			}
			return true;
		}

		// Legacy v0.1.0 reports without ProjectFile: only allow Cleanup deletion when the backup lives under THIS
		// project's default Saved/AssetMover/Backups directory (never a shared external backup folder).
		if (!IsPathUnderCurrentProjectDir(Report.BackupDir))
		{
			OutReason = FString::Printf(TEXT("This older backup (%s) has no recorded project owner and lives outside this project's Saved/AssetMover/Backups folder. Delete it manually if you are sure it belongs to this project."), *Report.BackupDir);
			return false;
		}
		return true;
	}

	bool IsAnyCommandletProcessRunning()
	{
#if PLATFORM_WINDOWS
		const uint32 ThisProcessId = FPlatformProcess::GetCurrentProcessId();
		const FString ProjectPath = CanonicalProjectPath(GetProjectFileFull());
		FPlatformProcess::FProcEnumerator Processes;
		while (Processes.MoveNext())
		{
			const FPlatformProcess::FProcEnumInfo Info = Processes.GetCurrent();
			if (Info.GetPID() == ThisProcessId
				|| !Info.GetName().Equals(TEXT("UnrealEditor-Cmd.exe"), ESearchCase::IgnoreCase)
				|| !MayProcessTargetProject(Info.GetPID(), ProjectPath))
			{
				continue;
			}
			if (GetProcessState(Info.GetPID()) == EProcessState::Running)
			{
				return true;
			}
		}
#endif
		return false;
	}

	FString BuildProcessCommandLine(const TArray<FString>& Args, const FString& EnvCmdLineArgs)
	{
		// Rebuild the command line the engine sees: CommonUnixMain joins argv[1..] with spaces, quoting an argument that holds a
		// space (after the '=' of a -Key=Value switch), then the launcher appends " -EnvAfterHere " and UE-CmdLineArgs as is.
		FString CmdLine;
		for (int32 ArgIndex = 1; ArgIndex < Args.Num(); ++ArgIndex)
		{
			FString Arg = Args[ArgIndex];
			if (Arg.Contains(TEXT(" ")))
			{
				int32 Quote = 0;
				int32 Separator = INDEX_NONE;
				if (Arg.StartsWith(TEXT("-")) && Arg.FindChar(TEXT('='), Separator))
				{
					Quote = Separator + 1;
				}
				Arg = Arg.Left(Quote) + TEXT("\"") + Arg.Mid(Quote) + TEXT("\"");
			}
			CmdLine += TEXT(" ");
			CmdLine += Arg;
		}
		const FString Env = EnvCmdLineArgs.TrimStart();
		if (!Env.IsEmpty())
		{
			CmdLine += TEXT(" -EnvAfterHere ");
			CmdLine += Env;
		}

		return CmdLine;
	}

	bool DoOpenFilesShowAnotherProject(const TArray<FString>& OpenFiles, const FString& ProjectPath, const FString& CmdLine,
		TFunctionRef<bool(const FString& Folder)> HasProjectFile)
	{
		for (const TCHAR* Switch : { TEXT("abslog="), TEXT("saveddir="), TEXT("userdir=") })
		{
			if (CmdLine.Contains(Switch, ESearchCase::IgnoreCase))
			{
				return false;
			}
		}
		const FString ProjectDir = CanonicalProjectPath(FPaths::GetPath(ProjectPath));
		const ESearchCase::Type Case = PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
		bool bOtherProjectLog = false;
		for (const FString& OpenFile : OpenFiles)
		{
			FString Path = OpenFile;
			FPaths::NormalizeFilename(Path);
			FPaths::CollapseRelativeDirectories(Path);
			if (FPaths::IsRelative(Path))
			{
				continue;
			}
			// Sockets, pipes and anonymous files are not paths. Anything open inside this project's folder means it may be in use.
			const FString Canonical = CanonicalProjectPath(Path);
			if (Canonical.Equals(ProjectDir, Case) || FPaths::IsUnderDirectory(Canonical, ProjectDir))
			{
				return false;
			}
			const FString LogsDir = FPaths::GetPath(Path);
			const FString SavedDir = FPaths::GetPath(LogsDir);
			const FString Folder = FPaths::GetPath(SavedDir);
			if (!Folder.IsEmpty()
				&& FPaths::GetCleanFilename(LogsDir).Equals(TEXT("Logs"), ESearchCase::IgnoreCase)
				&& FPaths::GetCleanFilename(SavedDir).Equals(TEXT("Saved"), ESearchCase::IgnoreCase)
				&& FPaths::GetExtension(Path).Equals(TEXT("log"), ESearchCase::IgnoreCase)
				&& HasProjectFile(Folder))
			{
				bOtherProjectLog = true;
			}
		}
		return bOtherProjectLog;
	}

	bool DoesProcessCommandLineTargetProject(const TArray<FString>& Args, const FString& EnvCmdLineArgs, const FString& ProjectPath,
		TFunctionRef<bool(const FString& RelativePath, FString& OutAbsolutePath)> ResolveRelative, bool* bOutNoProjectNamed)
	{
		if (bOutNoProjectNamed)
		{
			*bOutNoProjectNamed = false;
		}
		const FString CmdLine = BuildProcessCommandLine(Args, EnvCmdLineArgs);

		const FString ProjectName = FPaths::GetBaseFilename(ProjectPath);
		auto IsThisProjectFile = [&ProjectPath, &ProjectName, &ResolveRelative](const FString& Candidate) -> bool
		{
			const bool bSameName = FPaths::GetBaseFilename(Candidate).Equals(ProjectName, ESearchCase::IgnoreCase);
			FString Absolute = Candidate;
			if (FPaths::IsRelative(Candidate) && !ResolveRelative(Candidate, Absolute))
			{
				// Where it points cannot be seen, so only the name can tell (conservative).
				return bSameName;
			}
			if (CanonicalProjectPath(Absolute).Equals(ProjectPath, PLATFORM_WINDOWS ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive))
			{
				return true;
			}
			// When the named project file does not exist the engine looks the project up by its name instead.
			return bSameName && !FPaths::FileExists(Absolute);
		};
		auto IsProjectFileName = [](const FString& Name)
		{
			return FPaths::GetExtension(Name).Equals(TEXT("uproject"), ESearchCase::IgnoreCase);
		};

		// ParseGameProjectFromCommandLine: the first project= value (FParse::Value, so a quoted value may hold spaces) wins over a
		// first token that does not start with a dash. A value that is not a .uproject path is a game name when it is relative.
		FString ProjectOption;
		const bool bProjectOption = FParse::Value(*CmdLine, TEXT("project="), ProjectOption);
		const TCHAR* TokenStream = *CmdLine;
		FString FirstToken = FParse::Token(TokenStream, false);
		FirstToken.TrimStartInline();
		FString Chosen;
		if ((!FirstToken.IsEmpty() && !FirstToken.StartsWith(TEXT("-"))) || bProjectOption)
		{
			Chosen = ProjectOption.IsEmpty() ? FirstToken : ProjectOption;
		}
		if (Chosen.IsEmpty() || Chosen.StartsWith(TEXT("-")) || (!IsProjectFileName(Chosen) && !FPaths::IsRelative(Chosen)))
		{
			// No usable project named: the editor opens whichever project it remembers (or the project browser), which may be this one.
			if (bOutNoProjectNamed)
			{
				*bOutNoProjectNamed = true;
			}
			return true;
		}
		// Only the project the engine actually opens counts: a positional project file or a later project= that the first project=
		// overrides is not opened (UE-CmdLineArgs comes after the real command line, so a project= there loses to one on argv).
		return IsProjectFileName(Chosen) ? IsThisProjectFile(Chosen) : Chosen.Equals(ProjectName, ESearchCase::IgnoreCase);
	}

#if PLATFORM_WINDOWS
	bool ReadProcessLaunchInfo(uint32 ProcessId, FString& OutImagePath, TArray<FString>& OutArgs, FString& OutEnvCmdLineArgs)
	{
		OutImagePath.Reset();
		OutArgs.Reset();
		OutEnvCmdLineArgs.Reset();
		// The engine builds its command line from CommandLineToArgvW(GetCommandLineW()) and appends UE-CmdLineArgs from its
		// environment, so both are read from the process: its PEB (NtQueryInformationProcess, ProcessBasicInformation) points at
		// its RTL_USER_PROCESS_PARAMETERS. The 64-bit offsets used below are the ones winternl.h and every Windows version since
		// Vista share: PEB.ProcessParameters at 0x20; ImagePathName at 0x60, CommandLine at 0x70 and Environment at 0x80.
		struct FRemoteUnicodeString
		{
			USHORT Length;
			USHORT MaximumLength;
			PWSTR Buffer;
		};
		static_assert(sizeof(FRemoteUnicodeString) == 16, "UNICODE_STRING layout");
		struct FProcessBasicInformation
		{
			PVOID Reserved1;
			PVOID PebBaseAddress;
			PVOID Reserved2[2];
			ULONG_PTR UniqueProcessId;
			PVOID Reserved3;
		};
		using FNtQueryInformationProcess = LONG(WINAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
		static const FNtQueryInformationProcess NtQueryInformationProcess = []() -> FNtQueryInformationProcess
		{
			const HMODULE Ntdll = ::GetModuleHandleW(L"ntdll.dll");
			return Ntdll ? reinterpret_cast<FNtQueryInformationProcess>(reinterpret_cast<void*>(::GetProcAddress(Ntdll, "NtQueryInformationProcess"))) : nullptr;
		}();
		if (!NtQueryInformationProcess)
		{
			return false;
		}
		const HANDLE Process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, 0, static_cast<DWORD>(ProcessId));
		if (!Process)
		{
			return false;
		}
		ON_SCOPE_EXIT { ::CloseHandle(Process); };
		auto Read = [Process](const void* Address, void* Out, SIZE_T Size) -> bool
		{
			SIZE_T Done = 0;
			return Address && ::ReadProcessMemory(Process, Address, Out, Size, &Done) && Done == Size;
		};
		auto ReadString = [&Read](const FRemoteUnicodeString& Remote, FString& Out) -> bool
		{
			if (Remote.Length == 0)
			{
				Out.Reset();
				return true;
			}
			TArray<WCHAR> Chars;
			Chars.SetNumZeroed(Remote.Length / sizeof(WCHAR) + 1);
			if (!Read(Remote.Buffer, Chars.GetData(), Remote.Length))
			{
				return false;
			}
			Out = FString(reinterpret_cast<const TCHAR*>(Chars.GetData()));
			return true;
		};

		FProcessBasicInformation Basic = {};
		ULONG ReturnLength = 0;
		if (NtQueryInformationProcess(Process, 0 /* ProcessBasicInformation */, &Basic, sizeof(Basic), &ReturnLength) < 0 || !Basic.PebBaseAddress)
		{
			return false;
		}
		const uint8* Peb = static_cast<const uint8*>(Basic.PebBaseAddress);
		const uint8* Parameters = nullptr;
		if (!Read(Peb + 0x20, &Parameters, sizeof(Parameters)) || !Parameters)
		{
			return false;
		}
		FRemoteUnicodeString ImagePathName = {};
		FRemoteUnicodeString CommandLine = {};
		const uint8* Environment = nullptr;
		FString CommandLineText;
		if (!Read(Parameters + 0x60, &ImagePathName, sizeof(ImagePathName)) || !Read(Parameters + 0x70, &CommandLine, sizeof(CommandLine))
			|| !Read(Parameters + 0x80, &Environment, sizeof(Environment)) || !Environment
			|| !ReadString(ImagePathName, OutImagePath) || !ReadString(CommandLine, CommandLineText))
		{
			return false;
		}

		// The environment block ("NAME=value" strings, then an empty one) ends inside the memory region it starts in.
		MEMORY_BASIC_INFORMATION Region = {};
		if (::VirtualQueryEx(Process, Environment, &Region, sizeof(Region)) != sizeof(Region))
		{
			return false;
		}
		const SIZE_T Available = static_cast<SIZE_T>(static_cast<const uint8*>(Region.BaseAddress) + Region.RegionSize - Environment);
		const SIZE_T EnvBytes = FMath::Min<SIZE_T>(Available, 8 * 1024 * 1024) & ~static_cast<SIZE_T>(1);
		TArray<WCHAR> EnvChars;
		EnvChars.SetNumZeroed(static_cast<int32>(EnvBytes / sizeof(WCHAR)) + 1);
		if (EnvBytes == 0 || !Read(Environment, EnvChars.GetData(), EnvBytes))
		{
			return false;
		}
		// Variable names are matched without regard to case, as GetEnvironmentVariable does; the first one wins.
		static const TCHAR EnvPrefix[] = TEXT("UE-CmdLineArgs=");
		const int32 EnvPrefixLen = UE_ARRAY_COUNT(EnvPrefix) - 1;
		const int32 EnvCount = EnvChars.Num() - 1;
		for (int32 Index = 0; Index < EnvCount && EnvChars[Index] != 0;)
		{
			const TCHAR* Entry = reinterpret_cast<const TCHAR*>(&EnvChars[Index]);
			const int32 EntryLen = FCString::Strlen(Entry);
			if (EntryLen >= EnvPrefixLen && FCString::Strnicmp(Entry, EnvPrefix, EnvPrefixLen) == 0)
			{
				OutEnvCmdLineArgs = Entry + EnvPrefixLen;
				break;
			}
			Index += EntryLen + 1;
		}

		int32 ArgCount = 0;
		LPWSTR* ArgValues = ::CommandLineToArgvW(*CommandLineText, &ArgCount);
		if (!ArgValues)
		{
			return false;
		}
		for (int32 ArgIndex = 0; ArgIndex < ArgCount; ++ArgIndex)
		{
			OutArgs.Add(FString(reinterpret_cast<const TCHAR*>(ArgValues[ArgIndex])));
		}
		::LocalFree(ArgValues);
		return OutArgs.Num() > 0;
	}

	bool MayProcessTargetProject(uint32 ProcessId, const FString& ProjectPath)
	{
		FString ImagePath;
		TArray<FString> Args;
		FString EnvCmdLineArgs;
		if (!ReadProcessLaunchInfo(ProcessId, ImagePath, Args, EnvCmdLineArgs))
		{
			// Which project it runs cannot be read (for example an elevated process), so it may be this one.
			return true;
		}
		// The engine switches to its executable's folder before it reads the project, so a relative path is resolved there.
		auto ResolveAgainstExecutable = [&ImagePath](const FString& Relative, FString& OutAbsolute) -> bool
		{
			OutAbsolute = Relative;
			if (ImagePath.IsEmpty())
			{
				return false;
			}
			OutAbsolute = FPaths::GetPath(ImagePath) / Relative;
			return true;
		};
		return DoesProcessCommandLineTargetProject(Args, EnvCmdLineArgs, ProjectPath, ResolveAgainstExecutable);
	}
#endif

	bool IsAnyEditorRunning(TArray<uint32>* OutExitingEditors, bool bIgnoreOtherEditors, uint32 IgnoreProcessId, bool bCleanupStaleChildren)
	{
		// Active Asset Mover children for this project always block, regardless of bIgnoreOtherEditors.
		if (HasAnyRunningJobChild(nullptr, bCleanupStaleChildren))
		{
			return true;
		}

		const uint32 ThisProcessId = FPlatformProcess::GetCurrentProcessId();
#if PLATFORM_WINDOWS
		// bIgnoreOtherEditors only bypasses interactive UnrealEditor.exe (which may belong to another project);
		// UnrealEditor-Cmd.exe commandlets/workers always block so a surviving or concurrent writer cannot corrupt files.
		// Either is skipped when its command line and UE-CmdLineArgs show it runs another project; one that names no project, or
		// whose command line cannot be read, still counts.
		const FString ProjectPath = CanonicalProjectPath(GetProjectFileFull());
		bool bRunning = false;
		FPlatformProcess::FProcEnumerator Processes;
		while (Processes.MoveNext())
		{
			const FPlatformProcess::FProcEnumInfo Info = Processes.GetCurrent();
			const FString Name = Info.GetName();
			const bool bIsInteractiveEditor = Name.Equals(TEXT("UnrealEditor.exe"), ESearchCase::IgnoreCase);
			const bool bIsCommandlet = Name.Equals(TEXT("UnrealEditor-Cmd.exe"), ESearchCase::IgnoreCase);
			if (Info.GetPID() == ThisProcessId || Info.GetPID() == IgnoreProcessId
				|| (!bIsCommandlet && (!bIsInteractiveEditor || bIgnoreOtherEditors))
				|| !MayProcessTargetProject(Info.GetPID(), ProjectPath))
			{
				continue;
			}
			switch (GetProcessState(Info.GetPID()))
			{
			case EProcessState::Running:
				bRunning = true;
				break;
			case EProcessState::Exiting:
				if (OutExitingEditors)
				{
					OutExitingEditors->Add(Info.GetPID());
				}
				break;
			case EProcessState::Gone:
				break;
			}
		}
		return bRunning;
#elif PLATFORM_LINUX
		const FString ProjectPath = CanonicalProjectPath(GetProjectFileFull());
		FPlatformProcess::FProcEnumerator Processes;
		while (Processes.MoveNext())
		{
			const FPlatformProcess::FProcEnumInfo Info = Processes.GetCurrent();
			const uint32 Pid = Info.GetPID();
			if (Pid == ThisProcessId || Pid == IgnoreProcessId
				|| !FPaths::GetCleanFilename(Info.GetFullPath()).StartsWith(TEXT("UnrealEditor"), ESearchCase::CaseSensitive)
				|| GetProcessState(Pid) != EProcessState::Running)
			{
				continue;
			}
			const FString ProcRoot = FString::Printf(TEXT("/proc/%u"), Pid);
			std::FILE* File = std::fopen(TCHAR_TO_UTF8(*(ProcRoot / TEXT("cmdline"))), "rb");
			if (!File)
			{
				continue;
			}
			TArray<ANSICHAR> Bytes;
			Bytes.SetNumUninitialized(65536);
			const int32 Size = static_cast<int32>(std::fread(Bytes.GetData(), 1, Bytes.Num() - 1, File));
			std::fclose(File);
			Bytes[Size] = '\0';
			TArray<FString> Args;
			for (int32 Index = 0; Index < Size; Index += FCStringAnsi::Strlen(&Bytes[Index]) + 1)
			{
				Args.Add(UTF8_TO_TCHAR(&Bytes[Index]));
			}
			// The engine appends the UE-CmdLineArgs environment variable to its command line before choosing the project. Read it
			// from the process's starting environment (best effort: an unreadable environment is ignored).
			FString EnvCmdLineArgs;
			if (std::FILE* EnvFile = std::fopen(TCHAR_TO_UTF8(*(ProcRoot / TEXT("environ"))), "rb"))
			{
				TArray<ANSICHAR> EnvBytes;
				ANSICHAR Chunk[4096];
				size_t ChunkSize = 0;
				while (EnvBytes.Num() < 8 * 1024 * 1024 && (ChunkSize = std::fread(Chunk, 1, sizeof(Chunk), EnvFile)) > 0)
				{
					EnvBytes.Append(Chunk, static_cast<int32>(ChunkSize));
				}
				std::fclose(EnvFile);
				EnvBytes.Add('\0');
				const int32 EnvSize = EnvBytes.Num() - 1;
				static const ANSICHAR EnvPrefix[] = "UE-CmdLineArgs=";
				const int32 EnvPrefixLen = static_cast<int32>(sizeof(EnvPrefix)) - 1;
				for (int32 Index = 0; Index < EnvSize; Index += FCStringAnsi::Strlen(&EnvBytes[Index]) + 1)
				{
					if (FCStringAnsi::Strncmp(&EnvBytes[Index], EnvPrefix, EnvPrefixLen) == 0)
					{
						// getenv returns the first match.
						EnvCmdLineArgs = UTF8_TO_TCHAR(&EnvBytes[Index + EnvPrefixLen]);
						break;
					}
				}
			}
			auto ResolveAgainstCwd = [&ProcRoot](const FString& Arg, FString& OutPath) -> bool
			{
				OutPath = Arg;
				if (FPaths::IsRelative(Arg))
				{
					// Resolve the working directory first: collapsing ".." against /proc/<pid>/cwd would drop the link itself.
					// The engine switches to its binaries folder before it opens the project, so this is the folder it resolves against.
					char CwdBuffer[PATH_MAX];
					const ssize_t CwdLength = readlink(TCHAR_TO_UTF8(*(ProcRoot / TEXT("cwd"))), CwdBuffer, sizeof(CwdBuffer) - 1);
					if (CwdLength <= 0)
					{
						return false;
					}
					CwdBuffer[CwdLength] = '\0';
					OutPath = FString(UTF8_TO_TCHAR(CwdBuffer)) / Arg;
				}
				return true;
			};
			bool bNoProjectNamed = false;
			const bool bSameProject = DoesProcessCommandLineTargetProject(Args, EnvCmdLineArgs, ProjectPath, ResolveAgainstCwd, &bNoProjectNamed);
			if (bSameProject && bNoProjectNamed)
			{
				// An editor started without a project runs the one it remembers. Its open log shows which (when it is readable).
				TArray<FString> OpenFiles;
				IFileManager::Get().IterateDirectory(*(ProcRoot / TEXT("fd")), [&OpenFiles](const TCHAR* Link, bool) -> bool
				{
					char Target[PATH_MAX];
					const ssize_t Length = readlink(TCHAR_TO_UTF8(Link), Target, sizeof(Target) - 1);
					if (Length > 0 && Target[0] == '/')
					{
						Target[Length] = '\0';
						OpenFiles.Add(UTF8_TO_TCHAR(Target));
					}
					return true;
				});
				auto HasProjectFile = [](const FString& Folder)
				{
					TArray<FString> ProjectFiles;
					IFileManager::Get().FindFiles(ProjectFiles, *(Folder / TEXT("*.uproject")), true, false);
					return ProjectFiles.Num() > 0;
				};
				if (DoOpenFilesShowAnotherProject(OpenFiles, ProjectPath, BuildProcessCommandLine(Args, EnvCmdLineArgs), HasProjectFile))
				{
					continue;
				}
			}
			// Any interactive editor or commandlet running against this project can write its assets.
			if (bSameProject)
			{
				return true;
			}
		}
		return false;
#else
		// macOS: commandlets run the editor binary itself.
		FPlatformProcess::FProcEnumerator Processes;
		while (Processes.MoveNext())
		{
			const FPlatformProcess::FProcEnumInfo Info = Processes.GetCurrent();
			const uint32 ProcessId = Info.GetPID();
			// UnrealEditor and UnrealEditor-Cmd (GetCommandletExecutable uses the latter when it exists).
			if (ProcessId == ThisProcessId || ProcessId == IgnoreProcessId || !Info.GetName().StartsWith(TEXT("UnrealEditor"), ESearchCase::IgnoreCase))
			{
				continue;
			}
			const FString CmdLine = GetProcessCommandLine(ProcessId);
			// Ignoring other editors still leaves commandlets: whatever project they run, they can write assets without a window.
			const bool bMoverChild = CmdLine.Contains(TEXT("-AssetMoverChild"), ESearchCase::IgnoreCase)
				|| CmdLine.Contains(TEXT("-Worker="), ESearchCase::IgnoreCase)
				|| CmdLine.Contains(TEXT("-run="), ESearchCase::IgnoreCase);
			if (bMoverChild || !bIgnoreOtherEditors)
			{
				return true;
			}
		}
		return false;
#endif
	}

	FString GetEditorExecutable()
	{
		const FString Directory = FPaths::GetPath(FPlatformProcess::ExecutablePath());
#if PLATFORM_WINDOWS
		return Directory / TEXT("UnrealEditor.exe");
#elif PLATFORM_MAC
		// Inside UnrealEditor.app/Contents/MacOS, where commandlets run the editor binary itself.
		return Directory / TEXT("UnrealEditor");
#else
		return Directory / TEXT("UnrealEditor");
#endif
	}

	FString GetCommandletExecutable()
	{
		const FString Directory = FPaths::GetPath(FPlatformProcess::ExecutablePath());
#if PLATFORM_WINDOWS
		return Directory / TEXT("UnrealEditor-Cmd.exe");
#else
		const FString Cmd = Directory / TEXT("UnrealEditor-Cmd");
		return FPaths::FileExists(Cmd) ? Cmd : GetEditorExecutable();
#endif
	}

	bool LaunchRun(const FString& JobId, const FString& RunArguments, bool bGui, const FString& LogName, uint32& OutProcessId, FProcHandle& OutProcess, FString& OutError)
	{
		const FString Executable = GetCommandletExecutable();
		// Not LogPath: that is an engine log category, and MSVC rejects the shadowing (C4459).
		const FString RunLogPath = GetJobDirectory(JobId) / TEXT("logs") / LogName;
		FString Arguments = FString::Printf(TEXT("\"%s\" -run=AssetMover %s%s -stdout -FullStdOutLogOutput -unattended -nopause -nosplash -NoSound -SCCProvider=None -ABSLOG=\"%s\""),
			*GetProjectFileFull(), *RunArguments, bGui ? TEXT(" -Gui") : TEXT(""), *RunLogPath);
		// The display this process was told to use, so the run's window opens where this one did.
		FString VideoDriver;
		if (FParse::Value(FCommandLine::Get(), TEXT("sdlvideodriver="), VideoDriver))
		{
			Arguments += FString::Printf(TEXT(" -sdlvideodriver=%s"), *VideoDriver);
		}

		UE::HAL::FProcessStartInfo StartInfo;
		StartInfo.Uri = *Executable;
		StartInfo.Arguments = *Arguments;
		// With a window there is nothing to read in a console; without one, the console is how progress shows on
		// Windows. Elsewhere there is no console to show, and CloseProc would wait for a child that is not detached
		// while that child waits for this process to exit.
		StartInfo.bDetached = bGui || !PLATFORM_WINDOWS;
		StartInfo.bBreakawayFromJob = true;
		TTuple<FProcHandle, UE::HAL::EProcessId> Started = FPlatformProcess::CreateProc(StartInfo);
		if (!Started.Get<0>().IsValid())
		{
			// Breaking away fails when the editor's job object does not allow it.
			StartInfo.bBreakawayFromJob = false;
			Started = FPlatformProcess::CreateProc(StartInfo);
		}
		FProcHandle Process = Started.Get<0>();
		const uint32 ProcessId = static_cast<uint32>(Started.Get<1>());
		if (!Process.IsValid())
		{
			OutError = FString::Printf(TEXT("Could not start %s."), *Executable);
			return false;
		}
		UE_LOG(LogAssetMover, Display, TEXT("Started %s %s"), *Executable, *Arguments);
		OutProcessId = ProcessId;
		OutProcess = Process;
		return true;
	}

	FString UtcNow()
	{
		return FDateTime::UtcNow().ToIso8601();
	}

	FString MakeJobId()
	{
		return FDateTime::UtcNow().ToString(TEXT("%Y%m%d-%H%M%S")) + TEXT("-")
			+ FGuid::NewGuid().ToString(EGuidFormats::Digits).ToLower();
	}

	FString GetProjectLockName()
	{
		const FTCHARToUTF8 Project(*CanonicalProjectPath(GetProjectFileFull()));
		return TEXT("AssetMover-") + FMD5::HashBytes(reinterpret_cast<const uint8*>(Project.Get()), Project.Length());
	}

	bool IsValidJobId(const FString& JobId)
	{
		if (JobId.IsEmpty() || JobId.Len() > 80)
		{
			return false;
		}
		for (const TCHAR Char : JobId)
		{
			if (!FChar::IsAlnum(Char) && Char != TEXT('-') && Char != TEXT('_'))
			{
				return false;
			}
		}
		return true;
	}

	FString GetJobsDirectory()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Jobs"));
	}

	FString GetJobDirectory(const FString& JobId)
	{
		return GetJobsDirectory() / JobId;
	}

	FString GetQuarantineRoot()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("AssetMover/Quarantine"));
	}

	FString GetProjectFileFull()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
	}

	FString GetDefaultEngineIniPath()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectConfigDir() / TEXT("DefaultEngine.ini"));
	}

	TArray<FOrphanGroup> FindOrphanedExternalFiles(bool bConsiderLoadedPackages)
	{
		struct FStaleFile
		{
			FString RelativeDir;
			int64 Size = 0;
		};

		TArray<FOrphanGroup> Result;
		FString ContentDir;
		if (!ContentPathToDirectory(TEXT("/Game"), ContentDir))
		{
			return Result;
		}

		for (const TCHAR* FolderName : { ExternalActorsFolder, ExternalObjectsFolder })
		{
			const FString RootDir = ContentDir / FolderName;
			if (!IFileManager::Get().DirectoryExists(*RootDir))
			{
				continue;
			}

			TMap<FString, bool> OwnerCache;
			TSet<FString> LiveDirs;
			TArray<FStaleFile> StaleFiles;

			IFileManager::Get().IterateDirectoryStatRecursively(*RootDir, [&](const TCHAR* Path, const FFileStatData& StatData)
			{
				if (StatData.bIsDirectory)
				{
					return true;
				}
				FString Relative = FString(Path).Mid(RootDir.Len() + 1);
				Relative.ReplaceInline(TEXT("\\"), TEXT("/"));
				const FString RelativeDir = FPaths::GetPath(Relative);
				if (RelativeDir.IsEmpty())
				{
					return true;
				}

				TArray<FString> Parts;
				RelativeDir.ParseIntoArray(Parts, TEXT("/"));
				bool bOwned = false;
				FString Prefix;
				for (int32 Index = 0; Index < Parts.Num() && !bOwned; ++Index)
				{
					Prefix = Index == 0 ? Parts[0] : Prefix + TEXT("/") + Parts[Index];
					const FString Key = Prefix.ToLower();
					if (const bool* Cached = OwnerCache.Find(Key))
					{
						bOwned = *Cached;
						continue;
					}
					const FString LongName = TEXT("/Game/") + Prefix;
					const bool bIsOwner = IsMapPackageOnDisk(LongName)
						|| (bConsiderLoadedPackages && FPackageName::IsValidLongPackageName(LongName) && FindPackage(nullptr, *LongName) != nullptr);
					OwnerCache.Add(Key, bIsOwner);
					bOwned = bIsOwner;
				}

				if (bOwned)
				{
					FString Live;
					for (const FString& Part : Parts)
					{
						Live = Live.IsEmpty() ? Part.ToLower() : Live + TEXT("/") + Part.ToLower();
						LiveDirs.Add(Live);
					}
				}
				else
				{
					StaleFiles.Add({ RelativeDir, StatData.FileSize });
				}
				return true;
			});

			TMap<FString, FOrphanGroup> Groups;
			for (const FStaleFile& Stale : StaleFiles)
			{
				TArray<FString> Parts;
				Stale.RelativeDir.ParseIntoArray(Parts, TEXT("/"));
				FString Prefix;
				FString LowerPrefix;
				bool bFoundStaleFolder = false;
				for (const FString& Part : Parts)
				{
					Prefix = Prefix.IsEmpty() ? Part : Prefix + TEXT("/") + Part;
					LowerPrefix = LowerPrefix.IsEmpty() ? Part.ToLower() : LowerPrefix + TEXT("/") + Part.ToLower();
					if (!LiveDirs.Contains(LowerPrefix))
					{
						bFoundStaleFolder = true;
						break;
					}
				}
				if (!bFoundStaleFolder)
				{
					// The file shares its folder with a live map's actor folder; moving the folder would take live files too.
					continue;
				}
				FOrphanGroup& Group = Groups.FindOrAdd(LowerPrefix);
				Group.Directory = RootDir / Prefix;
				++Group.Files;
				Group.Bytes += Stale.Size;
			}
			for (TPair<FString, FOrphanGroup>& Pair : Groups)
			{
				Result.Add(MoveTemp(Pair.Value));
			}
		}

		Result.Sort([](const FOrphanGroup& A, const FOrphanGroup& B) { return A.Directory < B.Directory; });
		return Result;
	}

	TArray<FString> GetExternalDirectoriesForMap(const FString& MapPackageName)
	{
		TArray<FString> LongPaths = ULevel::GetExternalActorsPaths(MapPackageName);
		LongPaths.Append(ULevel::GetExternalObjectsPaths(MapPackageName));

		TArray<FString> Directories;
		for (const FString& LongPath : LongPaths)
		{
			FString Directory;
			if (ContentPathToDirectory(LongPath, Directory) && DirectoryHasFiles(Directory))
			{
				Directories.AddUnique(Directory);
			}
		}
		return Directories;
	}

	bool IsAnyPackageLoadedUnder(const FString& ContentPath)
	{
		for (TObjectIterator<UPackage> It; It; ++It)
		{
			if (IsUnderContentPath(It->GetName(), ContentPath))
			{
				return true;
			}
		}
		return false;
	}

	bool QuarantineDirectories(const TArray<FString>& Directories, const FString& Reason, FString& OutQuarantineDir, FString& OutError)
	{
		const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
		FString ContentDir;
		ContentPathToDirectory(TEXT("/Game"), ContentDir);

		OutQuarantineDir = GetQuarantineRoot() / (FDateTime::UtcNow().ToString(TEXT("%Y%m%d-%H%M%S")) + TEXT("-")
		+ FGuid::NewGuid().ToString(EGuidFormats::Digits).Right(12).ToLower());
		const FString ManifestPath = OutQuarantineDir / TEXT("manifest.txt");

		TArray<FString> Manifest;
		Manifest.Add(FString::Printf(TEXT("Asset Mover quarantine, %s"), *UtcNow()));
		Manifest.Add(FString::Printf(TEXT("Reason: %s"), *Reason));
		Manifest.Add(TEXT("To restore a folder, move it back to its original path with the editor closed."));
		Manifest.Add(FString());

		auto WriteManifest = [&]() -> bool
		{
			if (!WriteTextAtomically(ManifestPath, FString::Join(Manifest, TEXT("\n")) + TEXT("\n")))
			{
				OutError = FString::Printf(TEXT("Could not write quarantine manifest %s."), *ManifestPath);
				return false;
			}
			return true;
		};

		// Commit the manifest folder before moving any files so a write error or crash never leaves unrecoverable files.
		if (!WriteManifest())
		{
			return false;
		}

		bool bAllMoved = true;
		for (const FString& Directory : Directories)
		{
			const FString Full = FPaths::ConvertRelativePathToFull(Directory);
			const FString Relative = Full.StartsWith(ProjectDir) ? Full.Mid(ProjectDir.Len()) : FPaths::GetCleanFilename(Full);
			const FString Target = OutQuarantineDir / Relative;
			const FDirStats Stats = GetDirStats(Full);

			// Journal the mapping before moving; ListQuarantines ignores entries whose target folder does not exist.
			const int32 EntryIndex = Manifest.Add(FString::Printf(TEXT("%s  <-  %s  (%d files, %lld bytes)"), *Target, *Full, Stats.Files, Stats.Bytes));
			if (!WriteManifest())
			{
				bAllMoved = false;
				break;
			}

			FString MoveError;
			if (!MoveDirectory(Full, Target, MoveError))
			{
				bAllMoved = false;
				OutError = MoveError;
				// If a cross-volume move already published files at Target before failing cleanup, keep the restore
				// mapping in the manifest so Put back remains available in Cleanup.
				if (IFileManager::Get().DirectoryExists(*Target))
				{
					Manifest.Add(FString::Printf(TEXT("PARTIAL  %s  (%s)"), *Full, *MoveError));
				}
				else
				{
					Manifest[EntryIndex] = FString::Printf(TEXT("NOT MOVED  %s  (%s)"), *Full, *MoveError);
				}
				if (!WriteManifest())
				{
					break;
				}
				continue;
			}
			if (!ContentDir.IsEmpty())
			{
				PruneEmptyParents(Full, ContentDir / ExternalActorsFolder);
				PruneEmptyParents(Full, ContentDir / ExternalObjectsFolder);
			}
		}

		if (!WriteManifest())
		{
			bAllMoved = false;
		}
		return bAllMoved;
	}

	TArray<FQuarantineEntry> ListQuarantines()
	{
		TArray<FString> Names;
		IFileManager::Get().FindFiles(Names, *(GetQuarantineRoot() / TEXT("*")), false, true);
		Names.Sort([](const FString& A, const FString& B) { return A > B; });

		TArray<FQuarantineEntry> Entries;
		for (const FString& Name : Names)
		{
			FQuarantineEntry& Entry = Entries.AddDefaulted_GetRef();
			Entry.Directory = GetQuarantineRoot() / Name;
			TArray<FString> Lines;
			FFileHelper::LoadFileToStringArray(Lines, *(Entry.Directory / TEXT("manifest.txt")));
			for (const FString& Line : Lines)
			{
				if (Line.StartsWith(TEXT("Asset Mover quarantine, ")))
				{
					Entry.CreatedUtc = Line.Mid(24);
				}
				else if (Line.StartsWith(TEXT("Reason: ")))
				{
					Entry.Reason = Line.Mid(8);
				}
				else if (Line.Contains(TEXT("  <-  ")) && !Line.StartsWith(TEXT("NOT MOVED")))
				{
					FString Target, Rest;
					Line.Split(TEXT("  <-  "), &Target, &Rest);
					FQuarantinedFolder Folder;
					Folder.QuarantinedDir = Target;
					Rest.Split(TEXT("  ("), &Folder.OriginalDir, nullptr);
					if (Folder.OriginalDir.IsEmpty())
					{
						Folder.OriginalDir = Rest;
					}
					if (IFileManager::Get().DirectoryExists(*Folder.QuarantinedDir))
					{
						const FDirStats Stats = GetDirStats(Folder.QuarantinedDir);
						Folder.Files = Stats.Files;
						Folder.Bytes = Stats.Bytes;
						Entry.Folders.Add(Folder);
					}
				}
			}
			if (Entry.CreatedUtc.IsEmpty())
			{
				Entry.CreatedUtc = Name;
			}
		}
		return Entries;
	}

	bool RestoreQuarantine(const FQuarantineEntry& Entry, int32& OutRestored, FString& OutError)
	{
		OutRestored = 0;
		TArray<FString> Problems;
		for (const FQuarantinedFolder& Folder : Entry.Folders)
		{
			if (IFileManager::Get().DirectoryExists(*Folder.OriginalDir))
			{
				Problems.Add(FString::Printf(TEXT("%s exists again, so %s was left in the quarantine."), *Folder.OriginalDir, *Folder.QuarantinedDir));
				continue;
			}
			FString Error;
			if (!MoveDirectory(Folder.QuarantinedDir, Folder.OriginalDir, Error))
			{
				Problems.Add(Error);
				continue;
			}
			++OutRestored;
		}

		// Remove the quarantine once only its manifest and empty folders are left.
		TArray<FString> Remaining;
		IFileManager::Get().FindFilesRecursive(Remaining, *Entry.Directory, TEXT("*"), true, false);
		if (Remaining.Num() <= 1 && (Remaining.IsEmpty() || FPaths::GetCleanFilename(Remaining[0]) == TEXT("manifest.txt")))
		{
			FString Error;
			DeleteDirectory(Entry.Directory, Error);
		}
		else
		{
			TArray<FString> Lines;
			FFileHelper::LoadFileToStringArray(Lines, *(Entry.Directory / TEXT("manifest.txt")));
			Lines.Add(FString::Printf(TEXT("Restore attempted %s: %d folders moved back. %s"), *UtcNow(), OutRestored, *FString::Join(Problems, TEXT(" "))));
			FFileHelper::SaveStringArrayToFile(Lines, *(Entry.Directory / TEXT("manifest.txt")));
		}

		OutError = FString::Join(Problems, TEXT("\n"));
		return Problems.IsEmpty();
	}

	bool IsJobRunning(const FString& JobId)
	{
		FAssetMoverProgress Progress;
		return LoadJson(Progress, GetJobDirectory(JobId) / TEXT("progress.json"))
			&& Progress.ProcessId > 0
			&& Progress.ProcessId <= static_cast<int64>(MAX_uint32)
			&& static_cast<uint32>(Progress.ProcessId) != FPlatformProcess::GetCurrentProcessId()
			&& Progress.Status == TEXT("running")
			&& FPlatformProcess::IsApplicationRunning(static_cast<uint32>(Progress.ProcessId))
			&& IsProcessPossiblyUnrealEditor(static_cast<uint32>(Progress.ProcessId));
	}

	bool IsProcessPossiblyUnrealEditor(uint32 ProcessId)
	{
		// After a crash and a restart the recorded id can belong to an unrelated program. A process whose executable cannot be read
		// still counts (fail closed); one that is plainly not an editor or this engine's executable does not.
		const FString Executable = FPaths::GetBaseFilename(FPlatformProcess::GetApplicationName(ProcessId));
		return Executable.IsEmpty() || Executable.StartsWith(TEXT("UnrealEditor"), ESearchCase::IgnoreCase)
			|| Executable.Equals(FPaths::GetBaseFilename(FPlatformProcess::ExecutableName(false)), ESearchCase::IgnoreCase);
	}

	TArray<FString> ListJobIds()
	{
		TArray<FString> Names;
		IFileManager::Get().FindFiles(Names, *(GetJobsDirectory() / TEXT("*")), false, true);
		// Job ids start with a UTC timestamp, so name order is time order.
		Names.Sort([](const FString& A, const FString& B) { return A > B; });
		return Names;
	}
}
