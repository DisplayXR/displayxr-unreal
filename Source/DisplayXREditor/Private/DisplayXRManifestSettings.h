// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "Engine/Texture2D.h"
#include "DisplayXRManifestSettings.generated.h"

UENUM()
enum class EDisplayXRManifestCategory : uint8
{
	App     UMETA(DisplayName = "App"),
	Demo    UMETA(DisplayName = "Demo"),
	Test    UMETA(DisplayName = "Test"),
	Tool    UMETA(DisplayName = "Tool"),
};

UENUM()
enum class EDisplayXRStereoLayout : uint8
{
	SbsLr   UMETA(DisplayName = "Side-by-Side (Left|Right)"),
	SbsRl   UMETA(DisplayName = "Side-by-Side (Right|Left)"),
	Tb      UMETA(DisplayName = "Top|Bottom"),
	Bt      UMETA(DisplayName = "Bottom|Top"),
};

/**
 * Editor-only settings that describe an Unreal-built app to DisplayXR-compatible
 * workspace controllers (the DisplayXR Shell is the reference; third-party
 * verticals/kiosks/OEM-branded controllers may also play this role).
 *
 * The values live in Config/DefaultEditor.ini. Every Win64 game build turns
 * them into "<exe>.displayxr.json" next to the packaged executable
 * (DisplayXRCore.Build.cs), so a normal package needs no extra step. UBT cannot
 * read textures, so the editor exports the Icon / Icon3D textures to
 * Config/DisplayXR/Icon.png and Icon3D.png; commit those PNGs with the ini.
 */
UCLASS(config = Editor, defaultconfig, meta = (DisplayName = "DisplayXR Manifest"))
class UDisplayXRManifestSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	UDisplayXRManifestSettings();

	/** Display name shown on the launcher tile. Leave empty to use the project name. */
	UPROPERTY(EditAnywhere, Config, Category = "DisplayXR Manifest")
	FString AppName;

	/** Free-form category tag for the launcher. */
	UPROPERTY(EditAnywhere, Config, Category = "DisplayXR Manifest")
	EDisplayXRManifestCategory Category = EDisplayXRManifestCategory::App;

	/** Preferred display rendering mode at launch. */
	UPROPERTY(EditAnywhere, Config, Category = "DisplayXR Manifest")
	FString DisplayMode = TEXT("auto");

	/** One-line description for tooltips (max 256 chars). */
	UPROPERTY(EditAnywhere, Config, Category = "DisplayXR Manifest", meta = (MultiLine = true))
	FString Description;

	/** 2D tile icon (PNG, 512x512 recommended). Leave empty for text-only tile. Exported to Config/DisplayXR/Icon.png for the build. */
	UPROPERTY(EditAnywhere, Config, Category = "DisplayXR Manifest", meta = (AllowedClasses = "/Script/Engine.Texture2D"))
	TSoftObjectPtr<UTexture2D> Icon;

	/** Stereoscopic tile icon (1024x512 recommended for sbs). Enables 3D tile in launcher; needs Icon too. Exported to Config/DisplayXR/Icon3D.png for the build. */
	UPROPERTY(EditAnywhere, Config, Category = "DisplayXR Manifest", meta = (AllowedClasses = "/Script/Engine.Texture2D"))
	TSoftObjectPtr<UTexture2D> Icon3D;

	/** How the stereo pair is packed in the 3D icon. */
	UPROPERTY(EditAnywhere, Config, Category = "DisplayXR Manifest")
	EDisplayXRStereoLayout Icon3DLayout = EDisplayXRStereoLayout::SbsLr;

	/**
	 * When ON, Scripts/PackageApp.py also registers the packaged build in
	 * %LOCALAPPDATA%\DisplayXR\apps\ so DisplayXR-compatible workspace controllers
	 * (including the DisplayXR Shell) list it wherever it lives. Every package
	 * carries the manifest next to its exe either way, but that alone does not
	 * get it listed. To register a package made another way (e.g. Package
	 * Project), run Scripts/RegisterApp.py on it.
	 */
	UPROPERTY(EditAnywhere, Config, Category = "DisplayXR Manifest")
	bool bRegisterWithDisplayXR = false;

	/** Re-exports the icon PNGs the build packages, e.g. after a texture was reimported. */
	UFUNCTION(CallInEditor, Category = "DisplayXR Manifest", meta = (DisplayName = "Export Icons Now"))
	void ExportIconsNow();

	/**
	 * Writes Config/DisplayXR/Icon.png and Icon3D.png from the icon textures when
	 * their content changed (checked out / marked for add under revision control),
	 * and touches Intermediate/DisplayXR/icons.stamp so the next game build sees
	 * them. bRemoveUnset deletes the PNG of an icon that is not set. Failures are
	 * logged and shown as a toast; nothing is reported when nothing changed.
	 */
	void ExportIcons(bool bRemoveUnset) const;

	//~ UDeveloperSettings
#if WITH_EDITOR
	virtual FText GetSectionText() const override;
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

	/** Folder of the exported icon PNGs (tracked; DisplayXRCore.Build.cs reads it). */
	static FString GetIconExportDir();
};
