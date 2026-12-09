// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "DisplayXRRigComponent.h"
#include "DisplayXRCamera.generated.h"

/**
 * Camera-centric stereo rig for DisplayXR.
 *
 * Attach under the camera it drives (or anywhere on the same actor). The camera's
 * FOV and transform define the viewer; tunables control stereo separation and head
 * tracking. Only the rig on the camera the local player renders from is pushed
 * (see FDisplayXRRigManager).
 *
 * Mirrors DisplayXRCamera from the Unity plugin.
 */
UCLASS(ClassGroup = "DisplayXR", meta = (BlueprintSpawnableComponent, DisplayName = "DisplayXR Camera"))
class DISPLAYXRCORE_API UDisplayXRCamera : public UDisplayXRRigComponent
{
	GENERATED_BODY()

public:
	/** Scales inter-eye distance (0=mono, 1=full stereo). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DisplayXR|Camera", meta = (UIMin = "0.0", UIMax = "3.0"))
	float IpdFactor = 1.0f;

	/** Scales head-tracking parallax (0=no tracking, 1=full). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DisplayXR|Camera", meta = (UIMin = "0.0", UIMax = "3.0"))
	float ParallaxFactor = 1.0f;

	/** 1/convergence distance (0=infinity). Higher values bring convergence closer. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DisplayXR|Camera", meta = (UIMin = "0.0", UIMax = "10.0"))
	float InvConvergenceDistance = 1.0f;

	/**
	 * Keep depth constant as the convergence distance changes. On: the rig sends
	 * metersToVirtual = 1 / (InvConvergenceDistance * nominal viewer distance), so
	 * the camera rig's gain is 1 (the depth and head-motion parallax of the
	 * physical display) at any convergence distance. Off (default): metres stay
	 * metres, and depth fades as the convergence plane moves away (about 10x less
	 * at 10 m than at 1 m). No effect at infinite convergence (0).
	 * Even with this on, the nominal eye sits metersToVirtual x its height above
	 * the canvas centre, so a far convergence looks down at the true viewing angle.
	 * See XR_DXR_view_rig section 3.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "DisplayXR|Camera")
	bool bScaleDepthWithConvergence = false;

	virtual void BuildTunables(FDisplayXRTunables& OutTunables) override;

private:
	/** Cached initial FOV to prevent feedback loop with XR overrides. */
	float CachedFOV = 90.0f;
	bool bFOVCached = false;
};
