// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#include "DisplayXRManifestSettings.h"

#include "HAL/FileManager.h"
#include "ImageUtils.h"
#include "Internationalization/Text.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "UObject/SoftObjectPtr.h"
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

	// Brings one exported icon PNG in step with its setting. The PNG is a
	// tracked build input, so it is only rewritten when its bytes change.
	static void SyncIconPng(const TSoftObjectPtr<UTexture2D>& Setting, const FString& PngPath, bool bRemoveUnset)
	{
		IFileManager& FileManager = IFileManager::Get();
		if (Setting.IsNull())
		{
			if (bRemoveUnset && FileManager.FileExists(*PngPath))
			{
				if (FileManager.Delete(*PngPath, /*RequireExists=*/false, /*EvenReadOnly=*/false, /*Quiet=*/true))
				{
					UE_LOG(LogDisplayXRManifest, Log, TEXT("Removed %s (icon cleared)."), *PngPath);
				}
				else
				{
					UE_LOG(LogDisplayXRManifest, Warning, TEXT("Could not remove %s (icon cleared). Is it read-only or checked in?"), *PngPath);
				}
			}
			return;
		}

		UTexture2D* Texture = Setting.LoadSynchronous();
		if (!Texture)
		{
			UE_LOG(LogDisplayXRManifest, Warning, TEXT("Could not load icon texture '%s'; %s not updated."), *Setting.ToString(), *PngPath);
			return;
		}

		TArray64<uint8> Png;
		if (!EncodeTextureToPng(Texture, Png))
		{
			return;
		}

		TArray64<uint8> Existing;
		if (FileManager.FileExists(*PngPath) && FFileHelper::LoadFileToArray(Existing, *PngPath, FILEREAD_Silent) && Existing == Png)
		{
			return;
		}

		FileManager.MakeDirectory(*FPaths::GetPath(PngPath), /*Tree=*/true);
		if (!FFileHelper::SaveArrayToFile(Png, *PngPath))
		{
			UE_LOG(LogDisplayXRManifest, Warning, TEXT("Could not write %s. Is it read-only or checked in?"), *PngPath);
			return;
		}
		UE_LOG(LogDisplayXRManifest, Log, TEXT("Exported icon to %s. Commit it with Config/DefaultEditor.ini: game builds package it."), *PngPath);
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
	const FString Dir = GetIconExportDir();
	DisplayXRManifest::SyncIconPng(Icon, Dir / TEXT("Icon.png"), bRemoveUnset);
	DisplayXRManifest::SyncIconPng(Icon3D, Dir / TEXT("Icon3D.png"), bRemoveUnset);
}

#if WITH_EDITOR
void UDisplayXRManifestSettings::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	ExportIcons(/*bRemoveUnset=*/true);
	DisplayXRManifest::WarnIfIconMismatch(*this, /*bShowToast=*/false);
}
#endif
