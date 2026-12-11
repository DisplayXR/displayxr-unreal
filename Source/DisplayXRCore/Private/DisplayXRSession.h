// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"
#include "Async/Future.h"
#include "DisplayXRTypes.h"

// Include our bundled OpenXR headers (not from UE's OpenXRHMD module)
#include <openxr/openxr.h>

#include "Native/displayxr_extensions.h"

class FDisplayXRControllers;

/**
 * Ceiling on the views this plug-in renders and SUBMITS per frame.
 *
 * The plug-in begins its session on
 * XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO (DisplayXRSession.cpp,
 * xrBeginSession) and locates views with that same type. Since
 * displayxr-runtime@c1e4fe00d that type is conformant: it reports exactly 2
 * views, and xrEndFrame REJECTS a projection layer with viewCount > 2 under it
 * with XR_ERROR_VALIDATION_FAILURE. Submitting the active mode's tile count
 * therefore breaks the moment the runtime puts the panel into a mode with more
 * than two tiles.
 *
 * It costs no capability today: our CONTENT has only ever been two views
 * (FDisplayXRSession::GetViewData returns data for index 0/1 and false beyond),
 * and the runtime's under-submit contract composites a short submission
 * correctly — a 2-view submission in an N-tile mode paints tiles 0 and 1 of
 * that mode's grid. See
 * displayxr-runtime/docs/reference/view-configuration-model.md.
 *
 * FUTURE (the (ii) follow-up, not this change): to render genuine N-view
 * content the plug-in must enumerate
 * XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR (XR_DXR_display_info spec
 * v19), begin the session with it, locate with it, extend GetViewData past
 * index 1, and size the IPC array swapchain N slices wide instead of 2. Raising
 * this constant alone is NOT sufficient and would reintroduce the rejection.
 */
inline constexpr int32 DisplayXRMaxSubmittedViews = 2;

/**
 * N-view atlas tile layout, populated from the DisplayXR runtime's rendering
 * mode info. Drives render target sizing, view rect placement, and view count.
 *
 * Mode 0 (2D): 1x1 tiles @ scale 1x1 -> single full-res view
 * Mode 1 (3D): 2x1 tiles @ scale 0.5x0.5 -> two views in atlas
 * Extensible to any NxM layout.
 *
 * TWO DIFFERENT COUNTS LIVE HERE, and conflating them is the bug this struct's
 * accessors exist to prevent:
 *
 *  - GetTileCount() is TILE GEOMETRY — how many cells the runtime's active
 *    rendering mode divides the atlas into. It drives atlas sizing, per-view
 *    rect placement (AdjustViewRect), and the copy source offsets. It is
 *    whatever the mode says, up to N.
 *  - GetSubmittedViewCount() is the OPENXR VIEW COUNT — how many
 *    XrCompositionLayerProjectionView entries we hand xrEndFrame, how many
 *    CachedViews we compute, and how many array slices the IPC swapchain path
 *    writes. It is clamped to DisplayXRMaxSubmittedViews.
 *
 * They are equal on every mode that ships (2D 1x1, 3D 2x1). They diverge on a
 * >2-tile mode, where we paint tiles 0 and 1 of the mode's grid and let the
 * runtime's under-submit contract composite the rest.
 */
struct FDisplayXRViewConfig
{
	int32 TileColumns = 1;
	int32 TileRows = 1;
	float ScaleX = 1.0f;
	float ScaleY = 1.0f;
	int32 DisplayPixelW = 1920;
	int32 DisplayPixelH = 1080;

	/** Tiles in the active rendering mode's atlas grid. Geometry, not views. */
	int32 GetTileCount() const { return TileColumns * TileRows; }

	/**
	 * Views that carry content in a frame of this mode: the tile count
	 * clamped to DisplayXRMaxSubmittedViews, so 1 in a 1-tile (2D) mode.
	 *
	 * xrEndFrame always declares DisplayXRMaxSubmittedViews views (the
	 * PRIMARY_STEREO count); in a 2D frame view 1 repeats view 0. Declaring a
	 * single view is accepted only while a 1-view mode is active, and a 2D
	 * frame can still be in flight after the runtime switched to 3D.
	 */
	int32 GetSubmittedViewCount() const
	{
		return FMath::Clamp(GetTileCount(), 1, DisplayXRMaxSubmittedViews);
	}

	int32 GetTileW() const { return FMath::RoundToInt(DisplayPixelW * ScaleX); }
	int32 GetTileH() const { return FMath::RoundToInt(DisplayPixelH * ScaleY); }
	int32 GetAtlasW() const { return TileColumns * GetTileW(); }
	int32 GetAtlasH() const { return TileRows * GetTileH(); }
};

/**
 * One located hand (XR_EXT_hand_tracking), as cached by the session each
 * frame.
 *
 * Two frames, told apart by bRigFrame:
 *  - bRigFrame (runtime XR_DXR_view_rig spec >= 4, #2189): the session chained
 *    the view locate's rig on xrLocateHandJointsEXT and the runtime returned
 *    the joints in the RIG frame — the views' frame: origin at the rig pose
 *    (identity, so rig-local), canvas-centred, scaled like the eyes, radii
 *    scaled too. Nothing left to map but axes/units.
 *  - otherwise (older runtime): DISPLAY-PLANE space — OpenXR metres, origin at
 *    the physical display centre, +X right, +Y up, +Z toward the viewer: the
 *    LOCAL joint rebased by inv(XrViewDisplayRawDXR::displayPlanePose)
 *    (runtime #1370). Right only for a canvas centred on the display. Without
 *    the raw rig channel the LOCAL pose is kept as-is.
 * No UE conversion happens here: FDisplayXRHandTracking applies what is left
 * of the rig mapping (dxr_pose::HandRigMappingFor) and the axis/unit change.
 */
struct FDisplayXRHandSample
{
	struct FJoint
	{
		XrPosef Pose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
		float Radius = 0.0f;                 // metres
		XrSpaceLocationFlags Flags = 0;      // XR_SPACE_LOCATION_*_VALID/TRACKED_BIT
	};
	FJoint Joints[XR_HAND_JOINT_COUNT_EXT];

	/** XrHandJointLocationsEXT::isActive for the latest locate. */
	bool bActive = false;

	/** True once this hand has ever been located active. The joints are then
	 *  the LAST GOOD set even while bActive is false, so consumers can hold the
	 *  previous pose instead of popping to the origin (Epic's model). */
	bool bEverActive = false;

	/** True when Joints are already in the rig frame (see above). Travels with
	 *  the held joints, so a last-good set keeps the frame it was located in. */
	bool bRigFrame = false;

	/** Bumped on every locate pass; consumers refresh derived caches on change. */
	uint64 Generation = 0;
};

/**
 * The runtime's raw rig channel (XrViewDisplayRawDXR chained on
 * XrViewState::next), cached per locate: where the physical display plane
 * sits in the locate (LOCAL) space and the physical canvas size the rig math
 * ran on. Both feed the hand-joint mapping.
 */
struct FDisplayXRRigRaw
{
	XrPosef DisplayPlanePose = {{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
	float CanvasWidthMeters = 0.0f;
	float CanvasHeightMeters = 0.0f;
	bool bIsTracking = false;
	bool bValid = false;
};

/**
 * Where the 3D panel sits on the desktop (XR_DXR_display_info v16 / v18),
 * read once at init with the display info. Physical virtual-desktop pixels,
 * top-down, origin at the primary monitor's top-left: the space a
 * per-monitor-DPI-aware process (UE's default) places windows in.
 */
struct FDisplayXRDesktopPlacement
{
	/** The runtime answered with a position (v16 origin or v18 rect). (0,0) is a
	 *  real answer (a panel that is the primary monitor), so this flag, not the
	 *  value, says whether there is one. */
	bool bHasOrigin = false;
	/** v18 answered: Size, bIsPrimary, bPanelConfirmed and DeviceName are valid. */
	bool bHasFullInfo = false;
	FIntPoint Origin = FIntPoint::ZeroValue;
	/** The monitor's current desktop mode (v18). Zero when only v16 answered. */
	FIntPoint Size = FIntPoint::ZeroValue;
	bool bIsPrimary = false;
	/** v18: the runtime really located a 3D panel there (false = fallback to the
	 *  primary monitor, e.g. sim_display). */
	bool bPanelConfirmed = false;
	FString DeviceName;
};

/**
 * Cross-platform direct OpenXR session manager.
 *
 * Loads the DisplayXR OpenXR runtime directly (via LoadLibraryW on Windows,
 * dlopen on Mac), bypassing Unreal's OpenXR plugin entirely. Creates its own
 * XrInstance and XrSession, manages the OpenXR lifecycle, and provides
 * thread-safe access to eye tracking data and display info.
 *
 * Replaces both FDisplayXRExtensionPlugin (Windows/Android OpenXR hook path)
 * and FDisplayXRDirectSession (Mac direct path) with a single unified session.
 */
class FDisplayXRSession
{
public:
	FDisplayXRSession();
	~FDisplayXRSession();

	/**
	 * Initialize: load OpenXR loader, create instance, query display info.
	 * On Windows, session creation is deferred to CreateSessionWithGraphics
	 * (called from the compositor at first viewport draw) so the runtime's
	 * expensive session init is paid exactly once. On Mac/Linux a bare
	 * (graphics-less) session is created here — the only session path there.
	 */
	bool Initialize();

	/** Shutdown: destroy session + instance, unload loader. */
	void Shutdown();

	/** Per-frame tick: locate views, store eye positions (game thread). */
	void Tick();

	/**
	 * Drain xrPollEvent and advance the cached session state. MUST be called on
	 * the compositor thread (serialized with xrWaitFrame/Begin/End) — polling on
	 * the game thread while the compositor thread is mid-frame deadlocks the
	 * in-process native compositor. Handles XR_SESSION_STATE_STOPPING by ending
	 * the session and parking the frame loop, READY after that by beginning it
	 * again (see IsRestartWarming), and LOSS_PENDING / instance loss by parking
	 * it for good (see IsSessionLost). No-op until the session exists.
	 */
	void PumpEvents();

	/**
	 * True between the xrBeginSession of a session that was stopped and begun
	 * again (READY in PumpEvents) and its first VISIBLE/FOCUSED. The compositor
	 * thread submits empty frames meanwhile (the runtime only advances the
	 * state through frames) and calls OnRestartWarmFrame after each; the game
	 * thread gets no image until IsSessionRunning. Compositor thread only.
	 */
	bool IsRestartWarming() const { return bRestartWarming; }

	/** Compositor thread, after each empty warm-up frame: gives up waiting for
	 *  VISIBLE after as many frames as the warm-up at session creation, and
	 *  marks the session running anyway (the poll keeps advancing it). */
	void OnRestartWarmFrame();

	/**
	 * True once the runtime reported this session or its instance lost:
	 * XR_SESSION_STATE_LOSS_PENDING, XrEventDataInstanceLossPending, or
	 * XR_ERROR_SESSION_LOST / XR_ERROR_INSTANCE_LOST from a frame call or
	 * xrPollEvent (the runtime's IPC client reports a dead service only that
	 * way). The frame loop stays parked from then on; the device tears the
	 * compositor down and renders 2D. Cleared when a new session is created.
	 * Any thread.
	 */
	bool IsSessionLost() const { return bSessionLost.Load(); }

	/**
	 * True once the loss was of the instance (XrEventDataInstanceLossPending,
	 * or XR_ERROR_INSTANCE_LOST: over IPC, the service stopped). No session can
	 * start on it; cleared when PollInstanceRecreate puts a new instance in
	 * place. Any thread.
	 */
	bool IsInstanceLost() const { return bInstanceLost.Load(); }

	/** PollInstanceRecreate's answer. Ready and Failed are returned once. */
	enum class EInstanceRecreate : uint8
	{
		Idle,     // nothing running
		Running,  // the worker is still in the runtime
		Ready,    // a new instance and system are in place
		Failed,   // the runtime gave no instance; the session has none now
	};

	/**
	 * After a loss, with no compositor thread running: destroy the session if
	 * one is left, drop the old instance, and create a new instance and system
	 * on a worker thread. The runtime then picks its display again (the
	 * display, or sim_display if that is gone). On a worker because
	 * xrCreateInstance can take long: over IPC the runtime starts its service
	 * and waits for it. Until PollInstanceRecreate returns, the session has no
	 * instance, so nothing else calls into the runtime. Game thread. False when
	 * one is already running or no runtime is loaded.
	 */
	bool BeginInstanceRecreate();

	/** Game thread. On Ready the new instance is stored, its action set
	 *  created and the display info read again, and the loss is cleared. */
	EInstanceRecreate PollInstanceRecreate();

	/** Compositor thread: flag the loss (see IsSessionLost) and park the frame
	 *  loop. Why names the source, for the log; bInstance marks an instance
	 *  loss (see IsInstanceLost). Idempotent. */
	void MarkSessionLost(const TCHAR* Why, bool bInstance = false);

	/**
	 * Destroy the session and its children (hand trackers, action spaces, view
	 * space), ending it first if it is still running; the instance stays. The
	 * mode table and a RequestDisplayMode still waiting for its answer go with
	 * it. Game thread, with no compositor thread running: Shutdown (after its
	 * runtime-unloaded check), and the device after a loss once the compositor
	 * is gone.
	 */
	void DestroySession();

	/** Check if the session is active (instance created, display info available). */
	bool IsActive() const { return bActive; }

	/** Check if the OpenXR session handle has been created. */
	bool IsSessionCreated() const { return Session != XR_NULL_HANDLE; }

	// --- Data access (thread-safe via double buffering) ---

	/** Get display info (written once at init). */
	FDisplayXRDisplayInfo GetDisplayInfo() const { return DisplayInfo; }

	/** Where the 3D panel sits on the desktop (written once at init). */
	FDisplayXRDesktopPlacement GetDesktopPlacement() const { return DesktopPlacement; }

	/** Get current view config (tile layout, driven by display mode). */
	FDisplayXRViewConfig GetViewConfig() const;

	/** Latest per-view positions from xrLocateViews: XrView.pose.position of
	 *  views 0/1 in the LOCAL locate space. With XR_DXR_view_rig chained (an
	 *  identity rig pose) these are render-ready view positions relative to
	 *  the rig origin (display plane centre / camera), rig factors applied,
	 *  in OpenXR axes; metres x metersToVirtual for the camera rig (1 unless
	 *  bScaleDepthWithConvergence is on), metres
	 *  x VirtualDisplayHeight / canvas height for the display rig. Not the raw
	 *  tracked eyes (those are XrViewDisplayRawDXR::rawEyes). Zero before the
	 *  first locate. bOutTracked = XR_VIEW_STATE_POSITION_TRACKED_BIT. */
	void GetEyePositions(FVector& OutLeft, FVector& OutRight, bool& bOutTracked) const;

	/** Get the runtime-located per-view pose (position + orientation) and the
	 *  off-axis (Kooima) fov for view i (0=left, 1=right) from xrLocateViews.
	 *  Submit these in the projection layer (matches cube_handle_d3d12_win).
	 *  Returns false if ViewIndex is out of range. */
	bool GetViewData(int32 ViewIndex, FVector& OutPos, FQuat& OutOrient, XrFovf& OutFov) const;

	/** Request the 2D or the 3D rendering mode (and the matching hardware
	 *  state). Returns true when the request was sent. It does NOT change the
	 *  view config: the runtime answers later with a rendering-mode-changed
	 *  event (PumpEvents applies the new layout) or a request-denied event.
	 *  Exported: the editor module calls this (via FDisplayXRPlatform's inline
	 *  helper) to hand the panel back to 2D when a PIE session ends. */
	DISPLAYXRCORE_API bool RequestDisplayMode(bool bMode3D);

	/**
	 * Runtime-owned atlas capture (XR_DXR_atlas_capture). Latches a request for
	 * the runtime to write the session's multi-view atlas to
	 * "<PathPrefix>_atlas_<viewCount>_<cols>x<rows>.png" at the given stage.
	 * Non-blocking; the PNG lands at the next composed frame. Returns false if the
	 * extension is unavailable.
	 * @param PathPrefixUtf8  Output path WITHOUT extension (runtime appends the
	 *                        "_atlas_<viewCount>_<cols>x<rows>.png" suffix).
	 * @param bProjectionOnly PROJECTION_ONLY (true) vs POST_COMPOSE (false).
	 */
	bool CaptureAtlas(const FString& PathPrefixUtf8, bool bProjectionOnly = true);

	/** True if the runtime exported xrCaptureAtlasDXR and it resolved. */
	bool HasAtlasCapture() const { return xrCaptureAtlasFunc != nullptr; }

	/** Create the OpenXR session with D3D graphics binding and HWND, then
	 *  begin it synchronously (the runtime posts READY at xrCreateSession).
	 *  Must be called once the game viewport and RHI device are available.
	 *
	 *  SharedTextureHandle (optional) switches the binding to TEXTURE mode: the
	 *  runtime weaves into that shared D3D texture instead of presenting to the
	 *  window; the HWND stays required as the display processor's phase anchor.
	 *  The handle is captured at session creation and the surface is never
	 *  reallocated (ADR-010) — size it via GetWorstCaseAtlasSize. */
	bool CreateSessionWithGraphics(void* D3DDevice, void* CommandQueue, void* WindowHandle,
		void* SharedTextureHandle = nullptr);

	/** True when the LIVE session was bound in texture mode (a shared-texture
	 *  handle rode the window-binding chain at xrCreateSession). Gates the
	 *  zone-scoped locate so it can never diverge from what the session was
	 *  actually created with. */
	bool IsTextureModeBound() const { return bTextureModeBound; }

	/**
	 * Park view location until the next CreateSessionWithGraphics.
	 *
	 * Called when an editor play session ends: the XrSession outlives PIE
	 * still bound to a window that no longer exists, and locating views
	 * against that zombie binding returns wild poses/fovs — the next Play then
	 * renders visible camera jumps until the rebind lands. Parked, LocateViews
	 * early-outs and the device keeps consuming the LAST GOOD view data:
	 * stale but stable. Unparked automatically by CreateSessionWithGraphics.
	 */
	void ParkForRebind() { bParkedForRebind.Store(true); }

	// --- Hand tracking (XR_EXT_hand_tracking) ---

	/** True when the instance enabled XR_EXT_hand_tracking, the system reports
	 *  supportsHandTracking and both XrHandTrackerEXT handles exist for the
	 *  live session. The one gate FDisplayXRHandTracking needs. */
	bool HasHandTracking() const { return bHandTrackersCreated; }

	/** The two halves of the gate above, for diagnostics. */
	bool HasHandTrackingExtension() const { return bHasHandTracking; }
	bool SystemSupportsHandTracking() const { return bSystemSupportsHandTracking; }

	/** Latest located hand snapshot (0 = left, 1 = right). Thread-safe
	 *  (double-buffered); joints are display-plane-relative, see the struct. */
	void GetHandSample(int32 HandIndex, FDisplayXRHandSample& Out) const;

	/** Generation of the latest snapshot (cheap "anything new?" probe before
	 *  copying a sample). Both hands share one generation. */
	uint64 GetHandSampleGeneration() const { return HandsBuffer[HandsReadIndex.Load()].Hands[0].Generation; }

	/** Latest raw rig channel (display plane pose in LOCAL, canvas size). */
	FDisplayXRRigRaw GetRigRaw() const;

	// --- Controllers / styluses (OpenXR actions, any input provider) ---

	/** The action set behind FDisplayXRControllerAPI. Never null between
	 *  construction and destruction; inert until an instance + session exist. */
	FDisplayXRControllers* GetControllers() const { return Controllers.Get(); }

	/** True when the instance enabled XR_LOGITECH_mx_ink_stylus_interaction. */
	bool HasStylusInteraction() const { return bHasStylusInteraction; }

	// --- Accessors for compositor integration ---

	XrSession GetXrSession() const { return Session; }
	XrInstance GetXrInstance() const { return Instance; }
	XrSpace GetXrSpace() const { return ViewSpace; }
	PFN_xrGetInstanceProcAddr GetXrGetInstanceProcAddr() const { return xrGetInstanceProcAddrFunc; }
	bool IsSessionRunning() const { return bSessionRunning.Load(); }

	/** Store predicted display time from compositor thread for xrLocateViews. */
	void SetPredictedDisplayTime(int64 Time) { PredictedDisplayTime.Store(Time); }

	/** Set tunables from game thread. */
	void SetTunables(const FDisplayXRTunables& InTunables);

	/** Read tunables (for device to pass to Kooima). */
	FDisplayXRTunables GetTunables() const;

	/** Set scene transform from game thread. */
	void SetSceneTransform(const FTransform& InTransform, bool bEnabled);

	/** Get scene transform data for the view-rig pose parameter. */
	void GetSceneTransform(FVector& OutPosition, FQuat& OutOrientation, bool& bOutEnabled) const;

	/** True when the runtime advertised XR_DXR_view_rig and it was enabled on
	 *  the instance, i.e. xrLocateViews returns render-ready XrView{pose, fov}.
	 *  When false the plugin has no view math of its own and cannot do stereo. */
	bool HasViewRig() const { return bHasViewRig; }

	/** True when the runtime advertised XR_DXR_display_zones and it was enabled
	 *  on the instance. A zone chained on xrLocateViews scopes the view-rig
	 *  framing to a window-pixel rect (the rect IS the canvas); the same zone
	 *  chained on the projection layer binds it at xrEndFrame. Required for the
	 *  weave-to-texture editor preview, whose canvas comes from the zone — with
	 *  no zone the runtime has a 0x0 canvas and writes nothing. */
	bool HasDisplayZones() const { return bHasDisplayZones; }

	/**
	 * Worst-case atlas size across all enumerated rendering modes (runtime
	 * ADR-010 / app-rules INV-4.2): max over modes of tileColumns×viewWidthPx by
	 * tileRows×viewHeightPx. This is the specified allocation size for both the
	 * app swapchain and the texture-mode shared surface — allocate once, never
	 * resize; a window resize changes zone rects, not the surface.
	 *
	 * On Windows the mode table is only enumerable once a session exists, but
	 * the shared texture must exist BEFORE xrCreateSession (its handle rides the
	 * window-binding chain) — so pre-session callers get the fallback: full
	 * panel pixels. That equals the true worst case for every current mode set
	 * (2D 1×1@1.0 dominates SBS 2×1@0.5); revisit if a mode ever exceeds
	 * tileColumns×viewScale == 1 per axis.
	 */
	void GetWorstCaseAtlasSize(uint32& OutW, uint32& OutH) const;

private:
	bool LoadOpenXRLoader();
	void UnloadOpenXRLoader();
	/** A created instance and system, and the optional extensions it enabled. */
	struct FCreatedInstance
	{
		XrInstance Instance = XR_NULL_HANDLE;
		XrSystemId SystemId = XR_NULL_SYSTEM_ID;
		uint32 ViewRigExtensionVersion = 0;
		bool bHasViewRig = false;
		bool bHasDisplayZones = false;
		bool bHasHandTracking = false;
		bool bHasStylusInteraction = false;
	};
	/** CreateInstanceAndSystem, then AdoptInstance. */
	bool CreateInstance();
	/** Probe the extensions, xrCreateInstance, xrGetSystem. Writes nothing but
	 *  Out, so the recreate worker can run it without this object. */
	static bool CreateInstanceAndSystem(PFN_xrGetInstanceProcAddr GetProcAddr, FCreatedInstance& Out);
	/** Store a created instance and create its action set. Game thread. */
	void AdoptInstance(const FCreatedInstance& Created);
	/** Enumerate instance extensions and test for one by name. Must be called
	 *  before xrCreateInstance — requesting an unsupported extension fails it. */
	static bool IsInstanceExtensionSupported(PFN_xrGetInstanceProcAddr GetProcAddr, const char* Name);
	/** Same enumeration, returning the advertised extensionVersion (0 = absent). */
	static uint32 GetInstanceExtensionVersion(PFN_xrGetInstanceProcAddr GetProcAddr, const char* Name);
	/** Bare (graphics-less) session — Mac/Linux only; Windows uses
	 *  CreateSessionWithGraphics exclusively. */
	bool CreateSession();
	void QueryDisplayInfo();
	/** At session creation: read the rendering-mode table, size the worst-case
	 *  atlas from it and set the view config from the mode the runtime reports
	 *  ACTIVE (isActive). A runtime may start a session in 2D (ADR-065: the
	 *  simulated display does), so 3D is not assumed. */
	void QueryRenderingModes();
	/** xrEnumerateDisplayRenderingModesDXR into OutModes (zeroed first, so a
	 *  runtime older than v13 leaves isActive false). False on failure. */
	bool EnumerateRenderingModes(TArray<XrDisplayRenderingModeInfoDXR>& OutModes) const;
	/** Re-read the mode table after a mode change the runtime reported, and
	 *  follow it: the mode whose modeIndex is PreferModeIndex if it is in the
	 *  table, else the active one. Any thread. */
	void RefreshRenderingModes(int32 PreferModeIndex, const TCHAR* Why);
	/** Runtimes without a mode table only: xrRequestDisplayModeDXR still
	 *  switched the rendering mode there and no mode event follows, so the
	 *  plug-in sets the old fixed layout itself (2x1 at half scale, or 1x1). */
	void ApplyPreTableLayout(bool bMode3D);
	/** Publish M's tile grid and view scale as the view config. Caller holds
	 *  RenderingModeLock. */
	void ApplyRenderingMode_Locked(const XrDisplayRenderingModeInfoDXR& M, const TCHAR* Why);
	void LocateViews();
	/** Per-frame, right after LocateViews (same thread, same display time):
	 *  xrLocateHandJointsEXT for both hands in ViewSpace, rebased into
	 *  display-plane space and double-buffered. */
	void LocateHandJoints();
	/** Create the left/right XrHandTrackerEXT for the live session; no-op
	 *  unless the extension is enabled and the system supports it. */
	bool CreateHandTrackers();
	/** Destroy the trackers. Must run BEFORE xrDestroySession (they are
	 *  session children) and resets the published samples to inactive. */
	void DestroyHandTrackers();
	/** Per-frame, right after LocateHandJoints (same thread, same display
	 *  time, same base space): xrSyncActions and locate the controller poses,
	 *  mapped into the rig frame of the latest view locate. */
	void SyncControllers();

	/** Before xrDestroySession of a RUNNING session: xrEndSession it, but only
	 *  in STOPPING (the one state OpenXR allows it in). From any other state it
	 *  calls xrRequestExitSession and drains the already-queued events once —
	 *  no waiting — so a runtime that posts STOPPING synchronously still gets
	 *  the clean end; otherwise the session is destroyed running, as before.
	 *  Clears bSessionRunning. No-op when no session is running. */
	void EndRunningSessionBeforeDestroy();

	// --- OpenXR state ---
	bool bActive = false;
	void* LoaderHandle = nullptr;

	XrInstance Instance = XR_NULL_HANDLE;
	XrSession Session = XR_NULL_HANDLE;
	XrSystemId SystemId = XR_NULL_SYSTEM_ID;
	XrSpace ViewSpace = XR_NULL_HANDLE;
	// Atomic: written by the warmup loop (game thread, during setup) and the
	// compositor-thread PumpEvents(); read by both threads (IsSessionRunning,
	// CompositorLoop park gate, Tick LocateViews gate).
	TAtomic<XrSessionState> SessionState{XR_SESSION_STATE_UNKNOWN};
	TAtomic<bool> bSessionRunning{false};
	// Set once when XR_SESSION_STATE_EXITING is handled, so the app requests
	// engine exit exactly once (PumpEvents runs every parked-loop iteration).
	bool bExitRequested = false;
	// A stopped session begun again, not yet VISIBLE (IsRestartWarming), and
	// the empty frames it may still take. Compositor thread only.
	bool bRestartWarming = false;
	int32 RestartWarmFramesLeft = 0;
	// Written by the compositor thread (MarkSessionLost) and by
	// CreateSessionWithGraphics; read by the game thread (the device).
	TAtomic<bool> bSessionLost{false};
	// Set with bSessionLost when the instance went too (IsInstanceLost).
	TAtomic<bool> bInstanceLost{false};
	// The worker BeginInstanceRecreate started; its result is the new instance
	// (XR_NULL_HANDLE when the runtime gave none). Game thread only.
	TFuture<FCreatedInstance> InstanceRecreate;
	// XR_DXR_view_rig availability, probed before xrCreateInstance.
	bool bHasViewRig = false;
	// Its advertised extensionVersion (0 = absent). Gates ONLY the rig-scoped
	// hand-joint locate (spec 4); the views gate on the name.
	uint32 ViewRigExtensionVersion = 0;
	// The rig the latest successful xrLocateViews chained (game thread only:
	// LocateViews writes it, LocateHandJoints chains a copy right after).
	enum class ELocatedRig : uint8 { None, Display, Camera };
	ELocatedRig LastLocatedRig = ELocatedRig::None;
	XrDisplayRigDXR LastDisplayRig = {XR_TYPE_DISPLAY_RIG_DXR};
	XrCameraRigDXR LastCameraRig = {XR_TYPE_CAMERA_RIG_DXR};
	// XR_DXR_display_zones availability, probed before xrCreateInstance.
	bool bHasDisplayZones = false;
	// Worst-case atlas dims across all enumerated rendering modes (INV-4.2),
	// updated by QueryRenderingModes. 0 until the mode table has been read.
	uint32 MaxAtlasW = 0;
	uint32 MaxAtlasH = 0;
	// Whether the live session was created with a shared-texture binding.
	bool bTextureModeBound = false;
	// Between editor play sessions: LocateViews early-outs so nothing consumes
	// the zombie window binding. Game thread writes, game thread reads (Tick);
	// atomic for cheap cross-thread visibility all the same.
	TAtomic<bool> bParkedForRebind{false};

	// Function pointers (resolved via xrGetInstanceProcAddr)
	PFN_xrGetInstanceProcAddr xrGetInstanceProcAddrFunc = nullptr;
	PFN_xrRequestDisplayModeDXR xrRequestDisplayModeFunc = nullptr;
	PFN_xrRequestDisplayRenderingModeDXR xrRequestDisplayRenderingModeFunc = nullptr;
	PFN_xrEnumerateDisplayRenderingModesDXR xrEnumerateDisplayRenderingModesFunc = nullptr;
	// The kind of the last RequestDisplayMode still waiting for the runtime's
	// answer: -1 none, 0 2D, 1 3D. Set on the game thread, read and cleared on
	// the compositor thread (PumpEvents), so one request gets one answer even
	// when it sent two calls (rendering mode + hardware state).
	TAtomic<int32> PendingModeRequest{-1};
	PFN_xrCaptureAtlasDXR xrCaptureAtlasFunc = nullptr;
	// Cached for the compositor-thread event pump (resolved lazily in PumpEvents).
	PFN_xrPollEvent xrPollEventFunc = nullptr;
	PFN_xrEndSession xrEndSessionFunc = nullptr;
	// Cached for the per-frame LocateViews (game thread; resolved lazily on the
	// first locate, cleared in UnloadOpenXRLoader with the resolver itself).
	PFN_xrLocateViews xrLocateViewsFunc = nullptr;

	// Display info (written once at init)
	FDisplayXRDisplayInfo DisplayInfo;
	FDisplayXRDesktopPlacement DesktopPlacement;

	// The rendering modes as last enumerated for the live session. Since
	// ADR-065 a driver exposes two modes, 0 = 2D and 1 = 3D, and mode 1's
	// layout depends on the driver's 3D kind, so the layout is always read
	// from this table. Re-read whenever a session is created.
	// RenderingModeLock guards it and serializes the view-config WRITERS:
	// the game thread (session setup, RequestDisplayMode) and the compositor
	// thread (PumpEvents) can both write it. Readers stay lock-free.
	TArray<XrDisplayRenderingModeInfoDXR> RenderingModes;
	mutable FCriticalSection RenderingModeLock;
	// modeIndex of the mode whose layout is applied now (ApplyRenderingMode_Locked),
	// INDEX_NONE before the first. Guarded by RenderingModeLock.
	int32 AppliedModeIndex = INDEX_NONE;

	// View config (updated on display mode change)
	FDisplayXRViewConfig ViewConfigBuffer[2];
	TAtomic<int32> ViewConfigReadIndex{0};

	// Double-buffered tunables
	FDisplayXRTunables TunablesBuffer[2];
	TAtomic<int32> TunablesReadIndex{0};

	// Scene transform
	struct FSceneTransformData
	{
		FVector Position = FVector::ZeroVector;
		FQuat Orientation = FQuat::Identity;
		FVector Scale = FVector::OneVector;
		bool bEnabled = false;
	};
	FSceneTransformData SceneTransformBuffer[2];
	TAtomic<int32> SceneTransformReadIndex{0};

	// Predicted display time from compositor thread's xrWaitFrame (for xrLocateViews)
	TAtomic<int64> PredictedDisplayTime{0};

	// Eye positions (written by Tick, read by game thread)
	struct FEyeData
	{
		FVector LeftEye = FVector::ZeroVector;
		FVector RightEye = FVector::ZeroVector;
		// Runtime-located per-view orientation + off-axis (Kooima) fov from
		// xrLocateViews — submit these in the projection layer instead of a
		// hardcoded fov, else the image is off-center / wrong aspect.
		FQuat LeftOrient = FQuat::Identity;
		FQuat RightOrient = FQuat::Identity;
		XrFovf LeftFov = {};
		XrFovf RightFov = {};
		bool bTracked = false;
	};
	FEyeData EyeDataBuffer[2];
	TAtomic<int32> EyeDataReadIndex{0};

	// --- XR_EXT_hand_tracking state ---
	// Probed before xrCreateInstance; cleared by the core-only retry.
	bool bHasHandTracking = false;
	// XrSystemHandTrackingPropertiesEXT::supportsHandTracking — the runtime
	// answers true only when a hand-tracking input provider claimed the roles.
	bool bSystemSupportsHandTracking = false;
	bool bHandTrackersCreated = false;
	XrHandTrackerEXT HandTrackers[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE}; // 0 = left, 1 = right
	PFN_xrCreateHandTrackerEXT xrCreateHandTrackerFunc = nullptr;
	PFN_xrDestroyHandTrackerEXT xrDestroyHandTrackerFunc = nullptr;
	PFN_xrLocateHandJointsEXT xrLocateHandJointsFunc = nullptr;
	uint64 HandGeneration = 0;
	// Both hands are located in one pass, so one double-buffered snapshot
	// (written by LocateHandJoints on the game thread, read anywhere).
	struct FHandsSnapshot
	{
		FDisplayXRHandSample Hands[2];
	};
	FHandsSnapshot HandsBuffer[2];
	TAtomic<int32> HandsReadIndex{0};

	// --- Controllers (XR actions) ---
	// Probed before xrCreateInstance; cleared by the core-only retry.
	bool bHasStylusInteraction = false;
	TUniquePtr<FDisplayXRControllers> Controllers;

	// Raw rig channel from the latest successful xrLocateViews.
	FDisplayXRRigRaw RigRawBuffer[2];
	TAtomic<int32> RigRawReadIndex{0};
};
