// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "HeadMountedDisplayBase.h"
#include "XRRenderTargetManager.h"
#include "SceneViewExtension.h"
#include "DisplayXRSession.h"
#include "DisplayXRCompositor.h"
#include "DisplayXRDebugCanvasLayers.h"
#include "RenderGraphBuilder.h"
#include "Misc/EngineVersionComparison.h"

/**
 * Custom HMD device for DisplayXR.
 *
 * Owns the HMD role via FHeadMountedDisplayBase so UE calls our
 * GetStereoProjectionMatrix, CalculateStereoViewOffset, AdjustViewRect at the
 * right seams -- before its own view construction runs. This eliminates all the
 * convention-fighting that plagued the OpenXR hook approach.
 *
 * Each frame in SetupViewFamily:
 *   1. Tick the session, which chains an XR_DXR_view_rig descriptor onto
 *      xrLocateViews so the RUNTIME owns the view math (#396 W7, ADR-024)
 *   2. Consume the render-ready XrView{pose, fov} it returns
 *   3. Convert fov to a UE reverse-Z projection (ProjectionMatrixFromFov);
 *      near/far and the depth convention stay app-side
 *   4. Cache per-view matrices and offsets for IStereoRendering overrides
 *
 * N-view atlas layout built on FHeadMountedDisplayBase + FXRRenderTargetManager.
 */
class FDisplayXRDevice
	: public FHeadMountedDisplayBase
	, public FXRRenderTargetManager
	, public FSceneViewExtensionBase
{
public:
	FDisplayXRDevice(const FAutoRegister& AutoRegister, FDisplayXRSession* InSession);
	virtual ~FDisplayXRDevice();

	// --- IXRTrackingSystem ---
	virtual FName GetSystemName() const override;
	virtual int32 GetXRSystemFlags() const override;
	virtual bool EnumerateTrackedDevices(TArray<int32>& OutDevices, EXRTrackedDeviceType Type) override;
	virtual bool GetCurrentPose(int32 DeviceId, FQuat& OutOrientation, FVector& OutPosition) override;
	/**
	 * A fixed light-field display is not a head-tracked camera. Same statement as
	 * GetCurrentPose returning false -- keep the two in step.
	 *
	 * FHeadMountedDisplayBase answers this with IsStereoEnabled() || IsHeadTrackingEnforced(),
	 * and IsStereoEnabled() is true for us whenever 3D runs, so the base class reports
	 * "head-tracked" whenever the plugin is loaded. Games branch on that to hand camera
	 * placement to the HMD. UCameraComponent::IsXRHeadTrackedCamera() is the gate, and a
	 * camera component that takes it drops its own view calculation: Lyra's discards its
	 * entire camera-mode-stack result (LyraCameraComponent.cpp, "In XR much of the camera
	 * behavior above is irrelevant"), which left the player view at the world origin and
	 * stopped control rotation from reaching the view at all.
	 *
	 * Our viewer tracking moves the eyes within the rig; it does not place the camera. The
	 * game keeps owning camera placement and only the per-eye offset comes from
	 * CalculateStereoViewOffset -- which ULocalPlayer::CalcSceneView applies off
	 * IsStereoscopic3D(), not off head tracking, so stereo is unaffected by this answer.
	 *
	 * Deferring to IsHeadTrackingEnforced() rather than returning a bare false honours
	 * vr.HeadTracking.bEnforced, the engine's only setter, for anyone who wants the
	 * head-tracked code paths back.
	 */
	virtual bool IsHeadTrackingAllowed() const override;
	virtual float GetWorldToMetersScale() const override;
	/**
	 * Tracking space -> world for this plug-in is the RIG: the camera the local
	 * player renders from (its view point, before the per-eye offset). That is
	 * the convention the eyes already follow — XrView.pose comes back rig-local
	 * because LocateViews submits an identity rig pose, and
	 * CalculateStereoViewOffset composes it onto the view rotation/location —
	 * so hand joints and anything else in "tracking space" compose the same way.
	 * FXRTrackingSystemBase's version derives it from the camera's attach
	 * parent (the HMD-on-a-pawn model), which is not this plug-in's model.
	 * Refreshed by SetupViewPoint each frame; game thread.
	 */
	virtual FTransform GetTrackingToWorldTransform() const override;
	/** XR_EXT_hand_tracking joints through the IHandTracker this module
	 *  registers (FDisplayXRHandTracking) — what Blueprint's
	 *  GetHandTrackingState and the XRVisualization helpers consume. Honours
	 *  XRSpaceType (world vs rig-local). */
	virtual void GetHandTrackingState(UObject* WorldContext, const EXRSpaceType XRSpaceType,
		const EControllerHand Hand, FXRHandTrackingState& HandTrackingState) override;
	virtual void ResetOrientationAndPosition(float Yaw) override;
	virtual void OnBeginPlay(FWorldContext& InWorldContext) override;
	// Every engine version: open the game window on the 3D display (#93). On
	// UE 5.8 also UpdateViewport's per-frame window work (#92, see below).
	virtual bool OnStartGameFrame(FWorldContext& WorldContext) override;

	/** Module startup, before UE creates the game window: seed -WinX/-WinY
	 *  with the panel origin so the window is created on the 3D display
	 *  instead of flashing on the primary monitor first (#93). */
	static void SeedGameWindowPosition();

	// --- IHeadMountedDisplay ---
	virtual bool IsHMDConnected() override;
	virtual bool IsHMDEnabled() const override;
	virtual void EnableHMD(bool bEnable) override;
	virtual bool GetHMDMonitorInfo(MonitorInfo& MonitorDesc) override;
	virtual void GetFieldOfView(float& InOutHFOVInDegrees, float& InOutVFOVInDegrees) const override;
	virtual void SetInterpupillaryDistance(float NewInterpupillaryDistance) override;
	virtual float GetInterpupillaryDistance() const override;
	virtual bool IsChromaAbCorrectionEnabled() const override;
	virtual IHeadMountedDisplay* GetHMDDevice() override;
	virtual bool GetHMDDistortionEnabled(EShadingPath ShadingPath) const override;
	virtual FIntPoint GetIdealDebugCanvasRenderTargetSize() const override;

	// --- IStereoRendering ---
	virtual IStereoLayers* GetStereoLayers() override;
	/** True unless 3D is unavailable (IsStereoUnavailable): then UE renders one
	 *  normal 2D view into its own window. */
	virtual bool IsStereoEnabled() const override;
	virtual bool EnableStereo(bool stereo) override;
	virtual void AdjustViewRect(const int32 ViewIndex, int32& X, int32& Y, uint32& SizeX, uint32& SizeY) const override;
	virtual FMatrix GetStereoProjectionMatrix(const int32 ViewIndex) const override;
	virtual void CalculateStereoViewOffset(const int32 ViewIndex, FRotator& ViewRotation,
		const float WorldToMeters, FVector& ViewLocation) override;
	virtual int32 GetDesiredNumberOfViews(bool bStereoRequested) const override;
	virtual TSharedPtr<IStereoRendering, ESPMode::ThreadSafe> GetStereoRenderingDevice() override;
	virtual IStereoRenderTargetManager* GetRenderTargetManager() override;

	// --- FXRRenderTargetManager ---
	virtual bool ShouldUseSeparateRenderTarget() const override;
	virtual void CalculateRenderTargetSize(const FViewport& Viewport, uint32& InOutSizeX, uint32& InOutSizeY) override;
	virtual bool NeedReAllocateViewportRenderTarget(const FViewport& Viewport) override;
#if UE_VERSION_OLDER_THAN(5, 8, 0)
	virtual void UpdateViewport(bool bUseSeparateRenderTarget, const FViewport& Viewport, SViewport* ViewportWidget) override;
	virtual bool AllocateRenderTargetTexture(uint32 Index, uint32 SizeX, uint32 SizeY, uint8 Format,
		uint32 NumMips, ETextureCreateFlags Flags, ETextureCreateFlags TargetableTextureFlags,
		FTextureRHIRef& OutTargetableTexture, FTextureRHIRef& OutShaderResourceTexture,
		uint32 NumSamples = 1) override;
	virtual bool AllocateRenderTargetTextures(uint32 SizeX, uint32 SizeY, uint8 Format,
		uint32 NumLayers, ETextureCreateFlags Flags, ETextureCreateFlags TargetableTextureFlags,
		TArray<FTextureRHIRef>& OutTargetableTextures,
		TArray<FTextureRHIRef>& OutShaderResourceTextures, uint32 NumSamples = 1) override;
#else
	// UE 5.8 dropped UpdateViewport and the singular allocator (#92):
	// OnStartGameFrame (declared above) does UpdateViewport's work, and the
	// plural allocator makes the target the singular one used to.
	virtual bool AllocateRenderTargetTextures(FRHICommandListBase& RHICmdList, uint32 SizeX, uint32 SizeY,
		uint8 Format, uint32 NumLayers, ETextureCreateFlags Flags, ETextureCreateFlags TargetableTextureFlags,
		TArray<FTextureRHIRef>& OutTargetableTextures,
		TArray<FTextureRHIRef>& OutShaderResourceTextures, uint32 NumSamples = 1) override;
#endif
	virtual int32 AcquireColorTexture() override;
	virtual EPixelFormat GetActualColorSwapchainFormat() const override;
	virtual void RenderTexture_RenderThread(FRDGBuilder& GraphBuilder, FRDGTextureRef BackBuffer,
		FRDGTextureRef SrcTexture, FVector2f WindowSize) const override;

	// --- FSceneViewExtensionBase ---
	virtual void SetupViewFamily(FSceneViewFamily& InViewFamily) override;
	virtual void SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView) override;
	virtual void SetupViewPoint(APlayerController* Player, FMinimalViewInfo& InViewInfo) override;
	virtual void SetupViewProjectionMatrix(FSceneViewProjectionData& InOutProjectionData) override;
	virtual void BeginRenderViewFamily(FSceneViewFamily& InViewFamily) override;
	virtual void PreRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView) override;
	virtual void PostRenderViewFamily_RenderThread(FRDGBuilder& GraphBuilder, FSceneViewFamily& InViewFamily) override;
	virtual int32 GetPriority() const override;
	virtual bool IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const override;

	using FSceneViewExtensionBase::IsActiveThisFrame;

	/**
	 * Destroy the compositor at the end of a play session, while the window it
	 * is bound to is still alive.
	 *
	 * Deliberately leaves compositor creation DISARMED: a trailing
	 * UpdateGameWindow during teardown would otherwise rebuild a compositor bound
	 * to a dying window. RearmCompositorCreation() re-opens creation when the
	 * next session starts. Safe to call when no compositor exists.
	 *
	 * Flushes rendering first: UE holds the OpenXR swapchain images as its
	 * viewport render targets (AllocateRenderTargetTextures hands them out
	 * zero-copy), so the compositor must not destroy the swapchain while the
	 * render thread may still touch those textures.
	 */
	void ShutdownCompositorForSessionEnd();

	/**
	 * Re-open deferred compositor creation for a new play session.
	 *
	 * Creation is one-shot per arming. Without this re-arm the second editor PIE
	 * session in a process would never build a compositor and stereo would
	 * silently stay off — the guard used to be a function-local static, so it
	 * latched for the whole editor run.
	 */
	void RearmCompositorCreation();

	/** The compositor, or null before deferred creation / after session-end
	 *  teardown. Game thread only — teardown resets it on the game thread. */
	FDisplayXRCompositor* GetCompositor() const { return Compositor.Get(); }

private:
	void ComputeViews();
	void ComputeMonoView(bool bUnionFovValid, const XrFovf& UnionFov);

	// Per-frame game-window work: cache the window handle, hook its WndProc,
	// create the compositor once, tick it. UpdateViewport (UE 5.7) or
	// OnStartGameFrame (UE 5.8) calls it with the game viewport's widget.
	void UpdateGameWindow(SViewport* ViewportWidget);

	// Where the atlas goes, decided the same way on every engine version.
	enum class EAtlasTarget : uint8
	{
		EngineDefault, // editor in-tab texture mode: the viewport's own target
		OwnTarget,     // one B8G8R8A8 target of ours (compositor not ready, or per-eye UI)
		Swapchain,     // the compositor's swapchain images, zero-copy
	};
	EAtlasTarget ChooseAtlasTarget(TArray<FTextureRHIRef>& OutSwapchainImages) const;

	/**
	 * 3D cannot run (bStereoUnavailable): the compositor failed to start, or
	 * the runtime lost the session or the instance and UpdateGameWindow tore
	 * the compositor down. Stereo is then reported off and the separate render
	 * target dropped, so UE renders one normal 2D view into its own window.
	 */
	bool IsStereoUnavailable() const;

	/**
	 * Game thread, from UpdateGameWindow, once the session reports itself lost:
	 * the compositor thread has parked. Flush rendering (UE may still hold the
	 * swapchain images as viewport targets), destroy the compositor (thread,
	 * swapchain, overlay window), then the lost session, and arm
	 * TickLossRecovery. Under the shell the app exits instead of falling back
	 * to 2D, because UE's own window stays hidden there.
	 */
	void ShutdownCompositorAfterSessionLoss();

	/** Create the compositor, and with it the session, for this window (or the
	 *  editor's override window). False, with no compositor, when there is no
	 *  D3D device or window, or the compositor could not start. */
	bool TryCreateCompositor(void* WindowHandle);

	/**
	 * After a loss, while UE renders 2D: bring 3D back. Once the wait is over,
	 * re-create the runtime instance on a worker thread
	 * (FDisplayXRSession::BeginInstanceRecreate), then create the compositor
	 * and the session on it here. Stereo turns on at the next OnStartGameFrame.
	 * A failed try doubles the wait, up to a cap. Game thread, from
	 * UpdateGameWindow.
	 */
	void TickLossRecovery(void* WindowHandle);

	FDisplayXRSession* Session = nullptr;
	TUniquePtr<FDisplayXRCompositor> Compositor;
	FVector PlayerViewLocation_GameThread = FVector::ZeroVector;
	FRotator PlayerViewRotation_GameThread = FRotator::ZeroRotator;

	// Per-view cached data (computed in SetupViewFamily, consumed by IStereoRendering)
	struct FPerViewData
	{
		FMatrix ProjectionMatrix = FMatrix::Identity;
		FVector Offset = FVector::ZeroVector;   // eye position relative to the camera, UE cm (X fwd, Y right, Z up)
		XrFovf Fov = {};                        // render-ready fov from the runtime; zero when invalid
		bool bValid = false;
	};
	TArray<FPerViewData> CachedViews;
	// Monoscopic view the engine asks for as eSSE_MONOSCOPIC. Under single-pass
	// stereo it is the ONE culling frustum for both eyes, so it must contain every
	// eye frustum (see ComputeMonoView); under multi-pass it only feeds
	// world-to-screen projections and stays the plain camera-apex union.
	FPerViewData CachedCenter;
	bool bInstancedStereoCompiledIn = false;
	FDisplayXRViewConfig CachedViewConfig;
	// CachedViewConfig as of the frame the render thread is on: SetupViewFamily
	// enqueues it ahead of the frame's rendering, so PostRenderViewFamily knows
	// the mode the frame was drawn in even after the runtime switched modes.
	// Written and read on the render thread only. Shared so the render command
	// holds it, not the device.
	struct FRenderThreadFrameConfig
	{
		FDisplayXRViewConfig VC;
		bool bSet = false;
	};
	TSharedRef<FRenderThreadFrameConfig, ESPMode::ThreadSafe> RenderThreadFrameConfig =
		MakeShared<FRenderThreadFrameConfig, ESPMode::ThreadSafe>();

	// One-shot reallocation trigger: fires true once when compositor becomes ready
	// so UE re-runs AllocateRenderTargetTextures with the new (swapchain) size.
	mutable bool bSwapchainRTReallocPending = true;

	// Guards the deferred one-shot compositor creation in UpdateGameWindow. A
	// member, not a function-local static: a static is process-lifetime, so the
	// second PIE session in an editor run could never rebuild the compositor.
	// RearmCompositorCreation() clears it.
	bool bCompositorCreationAttempted = false;

	// Windows: the move/resize WndProc subclass is removed at play-session end
	// (ShutdownCompositorForSessionEnd) so it does not outlive the PIE session
	// on the editor window, and must not be re-installed by a trailing
	// UpdateGameWindow before the next session starts. RearmCompositorCreation()
	// clears it. Never set in game mode (no session-end notification there).
	bool bWndProcHookSuppressed = false;

	// Set when 3D cannot run: a deferred compositor creation produced no
	// compositor (Initialize failed: UE not on D3D12, the runtime refused the
	// device, the session did not start; or no device/window to bind), or the
	// compositor was torn down after a session loss. Turns stereo off
	// (IsStereoUnavailable). Only UpdateGameWindow sets it, on the game thread
	// before the frame's draw, so stereo never flips in the middle of a frame
	// (the compositor thread flags a loss at any time; see
	// FDisplayXRSession::IsSessionLost). RearmCompositorCreation() clears it,
	// and so does OnStartGameFrame once TickLossRecovery brought 3D back.
	// Read from any thread like IsStereoEnabled().
	TAtomic<bool> bStereoUnavailable{false};

	// Loss recovery (TickLossRecovery). Game thread only. Armed by
	// ShutdownCompositorAfterSessionLoss (not under the shell, not with
	// r.DisplayXR.RecoverAfterLoss 0), disarmed once a compositor runs again.
	bool bLossRecoveryArmed = false;
	double LossRecoveryDelay = 0.0;      // seconds until the next try
	double LossRecoveryNextTime = 0.0;   // FPlatformTime::Seconds()
	double LossRecoveredTime = -1.0;     // when 3D last came back; -1: never
	// The compositor came back: OnStartGameFrame turns stereo on, before that
	// frame's viewport draw picks its render target, so it never turns on in
	// the middle of a frame (UpdateViewport, on UE 5.7, runs after that pick).
	bool bStereoResumePending = false;
	// Editor: from a play session's end to the next re-arm. No compositor may
	// be built then (see ShutdownCompositorForSessionEnd).
	bool bBetweenPlaySessions = false;

	// Host game window HWND, re-cached each UpdateGameWindow. Used per-frame in
	// ComputeViews to compute window-relative Kooima inputs (eye offset + screen
	// dims) so the off-axis frustum tracks the window as it moves/resizes.
	void* GameHWND = nullptr;

	// Cached window client-area pixel dims, refreshed by CacheWindowSize().
	// Read by const methods (AdjustViewRect, CalculateRenderTargetSize,
	// RenderTexture_RenderThread), hence mutable.
	mutable uint32 CachedWindowW = 0;
	mutable uint32 CachedWindowH = 0;

	// Query HWND client rect into the cached window dims. Falls back to the
	// DisplayXR panel pixel dims when HWND is stale / off-screen / platform-
	// unavailable, so the plugin still produces a valid content region.
	void CacheWindowSize() const;

	// --- Open on the 3D display (#93) ---

	// A windowed game opens where Windows puts it (the primary monitor), so it
	// is moved onto the panel once at start. Fullscreen modes need none of
	// this: UE sizes them from GetHMDMonitorInfo. Stage 0 = not tried yet,
	// 1 = moved, waiting for the DPI change to settle before the final fit,
	// 2 = done (or nothing to do).
	int32 WindowPlacementStage = 0;
	int32 WindowPlacementFramesLeft = 0;
	// Step 2 checks a windowed-fullscreen window still covers the panel
	// (after the DPI change) instead of centring a windowed one.
	bool bWindowPlacementFillsPanel = false;
	// SeedGameWindowPosition put -WinX/-WinY on the command line (the game did not).
	static bool bSeededGameWindowPosition;
	// After placement: a later switch into windowed fullscreen is checked once.
	int32 FullscreenFitFrames = 0;
	bool bFullscreenFitDone = false;
	void PlaceGameWindowOnDisplay();

	// --- 2D UI per eye tile (game path) — see Docs/DisplayXR/UICompositing.md ---

	// Latched from r.DisplayXR.UIPerEyeTiles at construction.
	bool bUIPerEyeTiles = true;

	// Latched at construction: the debug canvas (on-screen debug messages, stat
	// text, the console) is composited flat into every eye tile with the window
	// UI, instead of UE's default face-locked stereo layer. See GetStereoLayers().
	bool bDebugCanvasInUILayer = false;
	TUniquePtr<FDisplayXRDebugCanvasLayers> DebugCanvasLayers;

	// True when this frame's atlas goes through UE's own render target so the
	// window UI Slate paints can be composited into every eye tile: game path
	// only (editor texture mode and the IPC array-copy path keep their flows).
	bool UsesUIPerEyeTiles() const;

	// Atlas-target size for the per-eye UI path: the viewport's own size, clamped
	// to the swapchain. Deliberately not CacheWindowSize() — see the definition.
	bool GetUITargetSize(const FViewport& Viewport, uint32& OutW, uint32& OutH) const;

	// Render-thread hand-off between PostRenderViewFamily (atlas copied into an
	// acquired swapchain image, UE's RT cleared for Slate) and
	// RenderTexture_RenderThread (UI blended into each tile, image released).
	struct FPendingUIComposite
	{
		FTextureRHIRef Swapchain;
		TArray<FIntRect> TileRects;
		FDisplayXRFrameLayout Layout;   // handed to the release, for xrEndFrame
		bool IsValid() const { return Swapchain.IsValid(); }
		void Reset() { Swapchain = nullptr; TileRects.Reset(); Layout = FDisplayXRFrameLayout(); }
	};
	mutable FPendingUIComposite PendingUI_RT;
};
