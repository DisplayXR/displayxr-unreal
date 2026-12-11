// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "RHI.h"
#include "RHIResources.h"
#include "DisplayXRSession.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "HAL/Event.h"

/**
 * DisplayXR compositor integration with dedicated frame submission thread.
 *
 * Zero-copy pipeline: UE renders directly into OpenXR swapchain images.
 *
 *   Compositor thread (loop):
 *     1. xrWaitFrame  (blocks for vsync — off UE threads)
 *     2. xrBeginFrame
 *     3. Trigger BeginFrameReadyEvent
 *     4. Wait EndFrameReadyEvent (up to 50ms)
 *     5. xrEndFrame with projection layer (or empty frame on timeout)
 *
 *   Game thread (AcquireColorTexture):
 *     - Wait BeginFrameReadyEvent
 *     - xrAcquireSwapchainImage + xrWaitSwapchainImage
 *     - Return image index to UE
 *
 *   Render thread (after UE scene render):
 *     - Transition swapchain texture to Present
 *     - xrReleaseSwapchainImage
 *     - Trigger EndFrameReadyEvent
 */
class FCompositorRunnable;

/**
 * The layout one frame was rendered with: how many of its views carry content
 * (1 for a 2D frame) and where each sits in UE's atlas. The render thread
 * records it from the frame's own view family and hands it over with the
 * image; xrEndFrame declares it. The live view config cannot be used there:
 * the compositor thread pumps the runtime's events, so a 2D/3D switch can
 * land while a frame drawn in the old layout is still in flight, and that
 * frame used to be submitted with the new mode's rects (3D to 2D showed the
 * side-by-side atlas as one flat image for a frame).
 */
struct FDisplayXRFrameLayout
{
	int32 NumViews = 0;                        // 0: unknown, use the live config
	FIntRect Rects[DisplayXRMaxSubmittedViews];
	bool IsValid() const { return NumViews > 0; }
};

class FDisplayXRCompositor
{
	friend class FCompositorRunnable;
public:
	FDisplayXRCompositor(FDisplayXRSession* InSession);
	~FDisplayXRCompositor();

	bool Initialize(void* ParentHWND, void* D3DDevice, void* CommandQueue);
	void Shutdown();

	/** Check if compositor is initialized and thread is running. */
	bool IsReady() const { return bReady; }

	/** Tick: handle deferred swapchain creation after session is running. */
	void Tick();

	// --- UE render target integration ---

	/** Game thread: fill OutImages with wrapped swapchain FRHITextures. */
	bool GetSwapchainImagesRHI(TArray<FTextureRHIRef>& OutImages) const;

	/** Acquire the next swapchain image. Returns image index or -1 on failure.
	 *  Events + xr calls + atomics only — thread-agnostic despite the name.
	 *  Called by the engine's FSceneViewport from the game thread on the
	 *  zero-copy path, and by PostRenderViewFamily_RenderThread on both the
	 *  editor texture-mode and the per-eye-UI atlas-copy paths. */
	int32 AcquireImage_GameThread();

	/** Wrapped swapchain image for the editor atlas-copy path (#38). */
	FTextureRHIRef GetSwapchainImageRHI(int32 Index) const
	{
		return SwapchainImagesRHI.IsValidIndex(Index) ? SwapchainImagesRHI[Index] : FTextureRHIRef();
	}

	/** Render thread: release the acquired swapchain image and signal compositor to call xrEndFrame.
	 *  Layout is the one the frame was rendered with (see FDisplayXRFrameLayout). */
	void ReleaseImage_RenderThread(FRHICommandListImmediate& RHICmdList, FRHITexture* SwapchainTexture,
		const FDisplayXRFrameLayout& Layout = FDisplayXRFrameLayout());

	uint32 GetSwapchainWidth() const { return SwapchainWidth; }
	uint32 GetSwapchainHeight() const { return SwapchainHeight; }

	/** The HWND bound to the OpenXR session (the child overlay, or the parent in
	 *  the editor-override case). Under the shell the RUNTIME sizes this to the
	 *  workspace window, so UE + the plugin must measure THIS window (not UE's
	 *  own top-level window) for render/tile dims, else content can't track a
	 *  workspace resize. */
	void* GetBoundHWND() const { return ChildHWND ? ChildHWND : ParentHWND; }

	/** True on the IPC array path: each eye renders at the FIXED per-view slice
	 *  size (content fills the slice). AdjustViewRect must NOT window-scale tiles
	 *  there, else a smaller-than-display window underfills the fixed slice
	 *  (black band / shifted tile). Window-relative perspective is via Kooima. */
	bool UsesArrayCopyPath() const { return bUseCopyPath; }

	/** What UsesArrayCopyPath() will return once Init runs. Read from the
	 *  environment (XRT_FORCE_MODE=ipc, DISPLAYXR_WORKSPACE_SESSION), so it is
	 *  fixed for the process and known before the compositor exists. */
	static bool WantsArrayCopyPath();

	/** Texture-mode preview (#38): the woven output texture the runtime weaves
	 *  into, wrapped for UE sampling. Invalid outside texture mode or before
	 *  session creation. Game thread reads only (hand the ref to the render
	 *  thread via a render command). */
	FTextureRHIRef GetWovenTextureRHI() const { return WovenTextureRHI; }

	/** Frames submitted with a zone chained — i.e. frames the display
	 *  processor actually wove into the shared texture. The presenter waits
	 *  for a few of these before blitting, so a freshly created (black) woven
	 *  texture never covers the tab during session warmup. */
	int32 GetZonesFramesSubmitted() const { return ZonesFramesSubmitted.Load(); }

private:
	bool CreateChildWindow(void* InParentHWND);
	void DestroyChildWindow();
	// Texture-mode preview (#38): the shared D3D12 surface the runtime weaves
	// into. Worst-case-sized (ADR-010), allocated once before session creation,
	// never resized — zone rects change on resize, the surface does not.
	bool CreateWovenSharedTexture();
	void DestroyWovenSharedTexture();
	// Window-relative per-view tile dims from ParentHWND's client rect (matches the
	// device's AdjustViewRect math). The IPC array copy AND projection both call
	// this so UE's rendered tile, the copy source rect, and the submitted imageRect
	// all agree → content aspect tracks the window (correct under resize).
	void ComputeTileDims(int32& OutTW, int32& OutTH) const;
	bool CreateSwapchain();
	void DestroySwapchain();
	bool WrapSwapchainImagesAsRHI();
	bool CreateRuntimeQueue();
	bool CreateReleaseFence();
	/** Render thread, after the last UE write to the image being released:
	 *  signal ReleaseFence from UE's queue (through UE's RHI) and publish the
	 *  value on RuntimeQueue (#62). Publish only: nothing in the plug-in waits
	 *  on it; the runtime does (displayxr-runtime#2362). */
	void SignalReleaseFence_RenderThread(FRHICommandListImmediate& RHICmdList);
	bool ResolveXrFunctions();
	bool StartCompositorThread();
	void StopCompositorThread();

	// The compositor thread's main loop
	void CompositorLoop();

	FDisplayXRSession* Session = nullptr;
	bool bReady = false;
	bool bSwapchainCreated = false;

	// Child window
	void* ChildHWND = nullptr;
	void* ParentHWND = nullptr;
	// Shell: set once after clipping ParentHWND to an empty region to hide UE's
	// top-level mono window from the desktop without moving/resizing/restyling it.
	bool bWorkspaceWindowHidden = false;

	// UE's D3D12 device (borrowed, not owned) + dedicated runtime queue (owned)
	void* UEDevice = nullptr;
	void* UECommandQueue = nullptr;    // UE's main queue (not given to runtime)
	void* RuntimeQueue = nullptr;      // ID3D12CommandQueue* on UEDevice, for xrCreateSession

	// Release fence (#62): marks the point on UE's main queue (which rendered
	// the atlas, and on the IPC path also ran the slice copy) after which the
	// released image is complete, for a runtime reader to GPU-wait on
	// (displayxr-runtime#2362). Publish only. ID3D12Fence* on UEDevice,
	// created D3D12_FENCE_FLAG_SHARED (owned). Signalled from UE's queue with
	// ++ReleaseFenceValue at every xrReleaseSwapchainImage that follows UE work;
	// also attached to RuntimeQueue as private data (see AtlasHandoff.md,
	// "Release fence") so the runtime can GPU-wait on it from its own device.
	void* ReleaseFence = nullptr;
	uint64 ReleaseFenceValue = 0;      // render thread only

	// OpenXR swapchain
	XrSwapchain Swapchain = XR_NULL_HANDLE;
	struct FSwapchainImage { void* D3D12Resource = nullptr; };
	TArray<FSwapchainImage> SwapchainImages;
	TArray<FTextureRHIRef> SwapchainImagesRHI;
	uint32 SwapchainWidth = 0;
	uint32 SwapchainHeight = 0;
	int64 SwapchainFormat = 0;

	// --- IPC array path ---
	// The single-tiled arraySize=1 shared texture is non-coherent cross-process
	// from UE's process (proven: even a dedicated device's writes don't reach the
	// D3D11 service). The canonical stereo arraySize=2 swapchain IS coherent
	// (proven on UE's own device). So over IPC we render UE's two eyes SBS into a
	// private RT, then CopyTexture each eye into an arraySize=2 slice and submit
	// that. In-process keeps the v0.4.3 single-tiled zero-copy path unchanged.
	bool bUseCopyPath = false;                 // XRT_FORCE_MODE=ipc / DISPLAYXR_WORKSPACE_SESSION
	bool bWorkspaceSession = false;            // DISPLAYXR_WORKSPACE_SESSION (shell) — runtime owns the overlay size
	TArray<FTextureRHIRef> ArraySwapchainRHI;  // wrapped imported arraySize=2 images (copy DEST)
	// Per-view (per-slice) dims for the IPC array swapchain. MUST equal the tile
	// dims (content fills the slice, like Unity) — an oversized slice trips the
	// service's needs_scale → workspace scale-blit path which flips V (UE-only
	// upside-down under the shell). The private RT stays display-sized for SBS.
	uint32 SliceW = 0;
	uint32 SliceH = 0;

	// --- Texture-mode preview (#38) ---
	bool bSharedTextureMode = false;    // latched from FDisplayXRPlatform at Initialize
	void* WovenResource = nullptr;      // ID3D12Resource* (owned)
	void* WovenSharedHandle = nullptr;  // NT HANDLE passed to the runtime (owned)
	FTextureRHIRef WovenTextureRHI;     // UE wrap for the presenter's blit
	TAtomic<int32> ZonesFramesSubmitted{0}; // compositor thread writes, game thread reads

	// Compositor thread
	FRunnableThread* Thread = nullptr;
	TAtomic<bool> bThreadRunning{false};
	TAtomic<bool> bStopRequested{false};

	// Per-frame handshake
	FEvent* BeginFrameReadyEvent = nullptr;   // compositor → game (manual-reset)
	FEvent* EndFrameReadyEvent = nullptr;     // render → compositor (auto-reset)
	TAtomic<uint32> AcquiredImageIndex{~0u};
	TAtomic<bool> bImageAcquiredThisFrame{false};
	// The released image's layout: written by ReleaseImage_RenderThread before
	// it triggers EndFrameReadyEvent, read by the compositor thread after it.
	FDisplayXRFrameLayout ReleasedLayout;
	FCriticalSection ReleasedLayoutLock;
	TAtomic<int64> LastPredictedDisplayTime{0};

	// Frame stats
	int32 FrameCount = 0;

	// Cached OpenXR function pointers
	PFN_xrGetInstanceProcAddr xrGetInstanceProcAddrFunc = nullptr;

	typedef XrResult(XRAPI_PTR* PFN_xrWaitFrame)(XrSession, const XrFrameWaitInfo*, XrFrameState*);
	typedef XrResult(XRAPI_PTR* PFN_xrBeginFrame)(XrSession, const XrFrameBeginInfo*);
	typedef XrResult(XRAPI_PTR* PFN_xrEndFrame)(XrSession, const XrFrameEndInfo*);
	typedef XrResult(XRAPI_PTR* PFN_xrEnumerateSwapchainFormats)(XrSession, uint32_t, uint32_t*, int64_t*);
	typedef XrResult(XRAPI_PTR* PFN_xrCreateSwapchain)(XrSession, const XrSwapchainCreateInfo*, XrSwapchain*);
	typedef XrResult(XRAPI_PTR* PFN_xrDestroySwapchain)(XrSwapchain);
	typedef XrResult(XRAPI_PTR* PFN_xrEnumerateSwapchainImages)(XrSwapchain, uint32_t, uint32_t*, XrSwapchainImageBaseHeader*);
	typedef XrResult(XRAPI_PTR* PFN_xrAcquireSwapchainImage)(XrSwapchain, const XrSwapchainImageAcquireInfo*, uint32_t*);
	typedef XrResult(XRAPI_PTR* PFN_xrWaitSwapchainImage)(XrSwapchain, const XrSwapchainImageWaitInfo*);
	typedef XrResult(XRAPI_PTR* PFN_xrReleaseSwapchainImage)(XrSwapchain, const XrSwapchainImageReleaseInfo*);

	PFN_xrWaitFrame xrWaitFrameFunc = nullptr;
	PFN_xrBeginFrame xrBeginFrameFunc = nullptr;
	PFN_xrEndFrame xrEndFrameFunc = nullptr;
	PFN_xrEnumerateSwapchainFormats xrEnumerateSwapchainFormatsFunc = nullptr;
	PFN_xrCreateSwapchain xrCreateSwapchainFunc = nullptr;
	PFN_xrDestroySwapchain xrDestroySwapchainFunc = nullptr;
	PFN_xrEnumerateSwapchainImages xrEnumerateSwapchainImagesFunc = nullptr;
	PFN_xrAcquireSwapchainImage xrAcquireSwapchainImageFunc = nullptr;
	PFN_xrWaitSwapchainImage xrWaitSwapchainImageFunc = nullptr;
	PFN_xrReleaseSwapchainImage xrReleaseSwapchainImageFunc = nullptr;

};
