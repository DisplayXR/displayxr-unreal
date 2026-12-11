// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#include "DisplayXRManifestSettings.h"

#include "HAL/FileManager.h"
#include "ImageUtils.h"
#include "Internationalization/Text.h"
#include "Misc/FileHelper.h"
#include "Misc/DateTime.h"
#include "Misc/Paths.h"
#include "SourceControlHelpers.h"
#include "UObject/SoftObjectPtr.h"
#include "Framework/Application/SlateApplication.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Framework/Notifications/NotificationManager.h"

DEFINE_LOG_CATEGORY_STATIC(LogDisplayXRManifest, Log, All);

namespace DisplayXRManifest
{
	static bool EncodeTextureToPng(UTexture2D* Texture, TArray64<uint8>& OutPng)
	{
		FImage SourceImage;
		if (!FImageUtils::GetTexture2DSourceImage(Texture, SourceImage))
		{
			UE_LOG(LogDisplayXRManifest, Warning, TEXT("Failed to read source image for texture '%s'"), *Texture->GetName());
			return false;
		}
		if (!FImageUtils::CompressImage(OutPng, TEXT("png"), SourceImage))
		{
			UE_LOG(LogDisplayXRManifest, Warning, TEXT("Failed to PNG-compress texture '%s'"), *Texture->GetName());
			return false;
		}
		return true;
	}

	enum class ESyncResult
	{
		Unchanged,
		Changed,
		Failed,
	};

	// Brings one exported icon PNG in step with its setting. The PNG is a
	// tracked build input: it is only rewritten when its bytes change, and
	// under revision control (e.g. Perforce, where a submitted file is
	// read-only) it is checked out or marked for add / delete.
	static ESyncResult SyncIconPng(const TSoftObjectPtr<UTexture2D>& Setting, const FString& PngPath, bool bRemoveUnset, FText& OutError)
	{
		IFileManager& FileManager = IFileManager::Get();
		const bool bSourceControl = USourceControlHelpers::IsEnabled();
		const bool bExists = FileManager.FileExists(*PngPath);

		if (Setting.IsNull())
		{
			if (!bRemoveUnset || !bExists)
			{
				return ESyncResult::Unchanged;
			}
			// MarkFileForDelete also deletes the local file.
			const bool bDeleted = bSourceControl
				? USourceControlHelpers::MarkFileForDelete(PngPath, /*bSilent=*/true)
				: FileManager.Delete(*PngPath, /*RequireExists=*/false, /*EvenReadOnly=*/false, /*Quiet=*/true);
			if (!bDeleted || FileManager.FileExists(*PngPath))
			{
				OutError = FText::Format(NSLOCTEXT("DisplayXR", "IconRemoveFailed",
					"DisplayXR Manifest: could not remove {0} after the icon was cleared. Remove it by hand (is it read-only or locked by revision control?)."),
					FText::FromString(PngPath));
				return ESyncResult::Failed;
			}
			UE_LOG(LogDisplayXRManifest, Log, TEXT("Removed %s (icon cleared)."), *PngPath);
			return ESyncResult::Changed;
		}

		UTexture2D* Texture = Setting.LoadSynchronous();
		TArray64<uint8> Png;
		if (!Texture || !EncodeTextureToPng(Texture, Png))
		{
			OutError = FText::Format(NSLOCTEXT("DisplayXR", "IconEncodeFailed",
				"DisplayXR Manifest: could not export icon texture '{0}' to {1}."),
				FText::FromString(Setting.ToString()), FText::FromString(PngPath));
			return ESyncResult::Failed;
		}

		TArray64<uint8> Existing;
		if (bExists && FFileHelper::LoadFileToArray(Existing, *PngPath, FILEREAD_Silent) && Existing == Png)
		{
			return ESyncResult::Unchanged;
		}

		// A submitted file must be checked out before writing; a new one can
		// only be marked for add once it exists. A file the provider will not
		// take (e.g. ignored) is still written when it is writable.
		bool bTracked = true;
		if (bSourceControl && bExists)
		{
			bTracked = USourceControlHelpers::CheckOutOrAddFile(PngPath, /*bSilent=*/true);
			if (!bTracked && FileManager.IsReadOnly(*PngPath))
			{
				OutError = FText::Format(NSLOCTEXT("DisplayXR", "IconCheckoutFailed",
					"DisplayXR Manifest: could not check out {0}, so the icon was not updated. Check it out and press Export Icons Now."),
					FText::FromString(PngPath));
				return ESyncResult::Failed;
			}
		}
		FileManager.MakeDirectory(*FPaths::GetPath(PngPath), /*Tree=*/true);
		if (!FFileHelper::SaveArrayToFile(Png, *PngPath))
		{
			OutError = FText::Format(NSLOCTEXT("DisplayXR", "IconWriteFailed",
				"DisplayXR Manifest: could not write {0}. Is it read-only?"),
				FText::FromString(PngPath));
			return ESyncResult::Failed;
		}
		if (bSourceControl && !bExists)
		{
			bTracked = USourceControlHelpers::CheckOutOrAddFile(PngPath, /*bSilent=*/true);
		}
		if (!bTracked)
		{
			UE_LOG(LogDisplayXRManifest, Warning, TEXT("Exported %s but could not check it out or mark it for add; add it to revision control by hand."), *PngPath);
		}
		UE_LOG(LogDisplayXRManifest, Log, TEXT("Exported icon to %s. Commit it with Config/DefaultEditor.ini: game builds package it."), *PngPath);
		return ESyncResult::Changed;
	}

	// DisplayXRCore.Build.cs tracks this file so that the next game build sees
	// an icon PNG that did not exist when its makefile was made.
	static void TouchIconStamp()
	{
		const FString Stamp = FPaths::ProjectIntermediateDir() / TEXT("DisplayXR") / TEXT("icons.stamp");
		IFileManager::Get().MakeDirectory(*FPaths::GetPath(Stamp), /*Tree=*/true);
		if (!FFileHelper::SaveStringToFile(FDateTime::UtcNow().ToIso8601(), *Stamp))
		{
			UE_LOG(LogDisplayXRManifest, Warning, TEXT("Could not write %s; the next game build may miss the new icon until it is rebuilt."), *Stamp);
		}
	}

	static void ShowToast(const FText& Message, bool bWarning)
	{
		FNotificationInfo Info(Message);
		Info.ExpireDuration = bWarning ? 8.0f : 4.0f;
		Info.bFireAndForget = true;
		TSharedPtr<SNotificationItem> Item = FSlateNotificationManager::Get().AddNotification(Info);
		if (Item.IsValid())
		{
			Item->SetCompletionState(bWarning ? SNotificationItem::CS_Fail : SNotificationItem::CS_Success);
		}
	}

	// Keep the launcher tile icon and the Windows Start-Menu / taskbar icon in
	// sync. The Windows .ico that UE embeds in the PE is conventionally at
	// <Project>/Build/Windows/Application.ico (set via Project Settings ->
	// Platforms -> Windows -> Game Icon).
	static void WarnIfIconMismatch(const UDisplayXRManifestSettings& Settings, bool bShowToast)
	{
		const bool bManifestIconSet = !Settings.Icon.IsNull();
		const FString WindowsIcoPath = FPaths::ProjectDir() / TEXT("Build") / TEXT("Windows") / TEXT("Application.ico");
		const bool bWindowsIconSet = FPaths::FileExists(WindowsIcoPath);
		if (bManifestIconSet == bWindowsIconSet)
		{
			return;
		}

		const FText Msg = bManifestIconSet
			? NSLOCTEXT("DisplayXR", "IconMismatchWindowsMissing",
				"DisplayXR Manifest Icon is set, but Project Settings -> Platforms -> Windows -> Game Icon is not. Consider sharing one source asset.")
			: NSLOCTEXT("DisplayXR", "IconMismatchManifestMissing",
				"Project Settings -> Platforms -> Windows -> Game Icon is set, but DisplayXR Manifest Icon is not. Consider sharing one source asset.");
		UE_LOG(LogDisplayXRManifest, Warning, TEXT("%s"), *Msg.ToString());
		if (bShowToast)
		{
			ShowToast(Msg, /*bWarning=*/true);
		}
	}
}

UDisplayXRManifestSettings::UDisplayXRManifestSettings()
{
	CategoryName = FName(TEXT("Plugins"));
	SectionName = FName(TEXT("DisplayXRManifest"));
}

#if WITH_EDITOR
FText UDisplayXRManifestSettings::GetSectionText() const
{
	return NSLOCTEXT("DisplayXR", "DisplayXRManifestSection", "DisplayXR Manifest");
}
#endif

FString UDisplayXRManifestSettings::GetIconExportDir()
{
	// Must match DisplayXRCore.Build.cs.
	return FPaths::ProjectConfigDir() / TEXT("DisplayXR");
}

void UDisplayXRManifestSettings::ExportIconsNow()
{
	ExportIcons(/*bRemoveUnset=*/true);
	DisplayXRManifest::WarnIfIconMismatch(*this, /*bShowToast=*/true);
}

void UDisplayXRManifestSettings::ExportIcons(bool bRemoveUnset) const
{
	using namespace DisplayXRManifest;

	const FString Dir = GetIconExportDir();
	bool bChanged = false;
	auto Sync = [&](const TSoftObjectPtr<UTexture2D>& Setting, const TCHAR* FileName)
	{
		FText Error;
		switch (SyncIconPng(Setting, Dir / FileName, bRemoveUnset, Error))
		{
		case ESyncResult::Changed:
			bChanged = true;
			break;
		case ESyncResult::Failed:
			UE_LOG(LogDisplayXRManifest, Warning, TEXT("%s"), *Error.ToString());
			if (FSlateApplication::IsInitialized())
			{
				ShowToast(Error, /*bWarning=*/true);
			}
			break;
		case ESyncResult::Unchanged:
			break;
		}
	};
	Sync(Icon, TEXT("Icon.png"));
	Sync(Icon3D, TEXT("Icon3D.png"));
	if (bChanged)
	{
		TouchIconStamp();
	}
}

#if WITH_EDITOR
void UDisplayXRManifestSettings::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	ExportIcons(/*bRemoveUnset=*/true);
	DisplayXRManifest::WarnIfIconMismatch(*this, /*bShowToast=*/false);
}
#endif
