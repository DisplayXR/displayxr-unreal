// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/EngineSubsystem.h"
#include "DisplayXREvents.generated.h"

/** Why the runtime denied a 2D/3D request (XrDisplayModeDenialReasonDXR). */
UENUM(BlueprintType)
enum class EDisplayXRModeDenialReason : uint8
{
	Unknown,
	/** A workspace controller (the shell) owns the display mode. */
	WorkspaceOwnsMode,
	/** Only the focused app may change the mode. */
	NotFocused,
	/** No display processor to apply the request to. */
	NoDisplayProcessor,
	/** The display hardware refused the state. */
	DisplayProcessorRejected,
	/** A relay owns this session's mode. */
	RelayOwnsMode
};

DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FDisplayXRDisplayModeChanged, bool, bMode3D);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FDisplayXRDisplayModeRequestDenied, bool, bRequested3D, EDisplayXRModeDenialReason, Reason);

/**
 * DisplayXR runtime events for games, on the game thread.
 *
 * RequestDisplayMode only sends a request. The answer comes here:
 * OnDisplayModeChanged when the rendering mode changed (for any reason: the
 * game's request, the shell, a hotkey), or OnDisplayModeRequestDenied when the
 * runtime refused the game's request. A request for the mode already in use
 * is answered at once with OnDisplayModeChanged. Each request gets one answer;
 * a request the game has since replaced with a newer one gets none.
 *
 * Blueprint: Get Engine Subsystem (DisplayXR Events Subsystem), then bind.
 */
UCLASS()
class DISPLAYXRCORE_API UDisplayXREventsSubsystem : public UEngineSubsystem
{
	GENERATED_BODY()

public:
	/** The rendering mode changed, or the game asked for the mode already in use.
	 *  bMode3D is true for a 3D (multi-view) mode. */
	UPROPERTY(BlueprintAssignable, Category = "DisplayXR")
	FDisplayXRDisplayModeChanged OnDisplayModeChanged;

	/** The runtime denied the game's last RequestDisplayMode. The mode did not change. */
	UPROPERTY(BlueprintAssignable, Category = "DisplayXR")
	FDisplayXRDisplayModeRequestDenied OnDisplayModeRequestDenied;

	/** Any thread: broadcast on the game thread. */
	static void BroadcastDisplayModeChanged(bool bMode3D);
	static void BroadcastDisplayModeRequestDenied(bool bRequested3D, EDisplayXRModeDenialReason Reason);

	/** XrDisplayModeDenialReasonDXR value to the Blueprint enum. */
	static EDisplayXRModeDenialReason ReasonFromRuntime(int32 RuntimeReason);
};
