// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "IHeadMountedDisplayModule.h"
#include "RHIResources.h"

class FAutoConsoleCommand;
class FDisplayXRSession;
class FDisplayXRDevInputProcessor;
class FDisplayXRHandTracking;

/**
 * DisplayXR core module. Registers as an HMD module so UE picks our custom
 * FDisplayXRDevice as the active HMD (with higher priority than OpenXR/SteamVR).
 *
 * Creates and owns the FDisplayXRSession (direct OpenXR runtime connection).
 */
class FDisplayXRCoreModule : public IHeadMountedDisplayModule
{
public:
	// IModuleInterface
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

	// IHeadMountedDisplayModule
	virtual FString GetModuleKeyName() const override { return TEXT("DisplayXRCore"); }
	virtual bool IsHMDConnected() override;
	virtual TSharedPtr<IXRTrackingSystem, ESPMode::ThreadSafe> CreateTrackingSystem() override;
	virtual void GetModuleAliases(TArray<FString>& AliasesOut) const override;

	/** Get the session (for FDisplayXRPlatform routing). */
	DISPLAYXRCORE_API static FDisplayXRSession* GetSession();

	/** The IHandTracker implementation (XR_EXT_hand_tracking → UE hand
	 *  keypoints), registered as a modular feature for the module's lifetime.
	 *  Null only before StartupModule / after ShutdownModule. */
	DISPLAYXRCORE_API static FDisplayXRHandTracking* GetHandTracker();

	/**
	 * Tell the active DisplayXR stereo device that a play session is starting,
	 * re-opening deferred compositor creation.
	 *
	 * Pairs with NotifyPlaySessionEnded(). Without it the second PIE run in an
	 * editor session never gets a compositor and stereo silently stays off.
	 * No-op when DisplayXR is not the active XR system. Game thread only.
	 */
	DISPLAYXRCORE_API static void NotifyPlaySessionStarting();

	/**
	 * Tell the active DisplayXR stereo device that a play session ended, so it
	 * drops its compositor while the window it is bound to is still alive.
	 *
	 * Called by the editor module when PIE ends, before the preview window is
	 * destroyed. No-op when DisplayXR is not the active XR system. Game thread
	 * only.
	 */
	DISPLAYXRCORE_API static void NotifyPlaySessionEnded();

	/**
	 * Texture-mode preview (#38): the woven texture the runtime weaves into,
	 * wrapped for UE sampling. Invalid until the compositor has created the
	 * shared surface, and again after session-end teardown. Game thread only —
	 * the editor presenter polls this and hands the ref to the render thread
	 * via a render command.
	 */
	DISPLAYXRCORE_API static FTextureRHIRef GetWovenTextureRHI_GameThread();

	/**
	 * True while the active DisplayXR device has a compositor. The texture-mode
	 * preview checks it every tick: after a session loss the device tears the
	 * compositor down and UE renders 2D, so the preview must stop drawing the
	 * last woven frame over the viewport. Game thread only.
	 */
	DISPLAYXRCORE_API static bool HasCompositor_GameThread();

	/**
	 * Process-lifetime woven surface for the texture-mode preview: created on
	 * first use at the worst-case size (which never changes for a display) and
	 * REUSED across play sessions — creating a shared committed resource +
	 * RHI wrap costs ~1.5 s and was paid on every editor Play. Returns false
	 * only if D3D12 creation fails. Freed at module shutdown.
	 */
	DISPLAYXRCORE_API static bool GetOrCreateWovenSurface(uint32 W, uint32 H,
		void*& OutSharedHandle, FTextureRHIRef& OutTextureRHI);

private:
	void ReleaseWovenSurface();

	// Woven-surface cache (see GetOrCreateWovenSurface).
	void* WovenResource = nullptr;      // ID3D12Resource* (owned)
	void* WovenSharedHandle = nullptr;  // NT HANDLE (owned)
	FTextureRHIRef WovenTextureRHI;
	uint32 WovenW = 0, WovenH = 0;

	void RegisterDevInputProcessor();

	TSharedPtr<FDisplayXRSession> Session;
	// Destroyed before Session: it holds a raw pointer to it.
	TSharedPtr<FDisplayXRHandTracking> HandTracker;
	TSharedPtr<FDisplayXRDevInputProcessor> DevInputProcessor;
	TUniquePtr<FAutoConsoleCommand> AtlasCaptureCmd;
	FDelegateHandle PostEngineInitHandle;
	static FDisplayXRCoreModule* ModuleInstance;
};
