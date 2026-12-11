// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#include "DisplayXRDevice.h"
#include "DisplayXRStereoMath.h"
#include "DisplayXRRigManager.h"
#include "DisplayXRPlatform.h"
#include "DisplayXRHandTracking.h"
#include "Misc/App.h"          // FApp::GetInstanceId (GetHandTrackingState)
#include "StereoRenderUtils.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWindow.h"
#include "Engine/GameViewportClient.h"
#include "Slate/SceneViewport.h"
#include "Misc/EngineVersionComparison.h"
#include "HAL/PlatformApplicationMisc.h"
#include "Misc/CommandLine.h"
#include "UnrealEngine.h"
#include "DynamicRHI.h"
#include "SceneInterface.h"   // FSceneInterface::GetWorld (rig manager push)
#include "SceneView.h"
#include "Camera/CameraTypes.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/Pawn.h"
#include "RenderingThread.h"   // FlushRenderingCommands
#include "RenderGraphUtils.h"  // RegisterExternalTexture (editor atlas-copy path)
#include "XRCopyTexture.h"     // AddXRCopyTexturePass (format-safe blit, XRBase)

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <windows.h>
#include <shellscalingapi.h>
#include "Windows/HideWindowsPlatformTypes.h"
#pragma comment(lib, "Shcore.lib")
#endif

// Whether window rects are in physical pixels: the process's own DPI
// awareness, which DisplayXRCore sets to per-monitor at startup. Not
// FPlatformApplicationMisc::IsHighDPIAwarenessEnabled(): that is Slate's UI
// scaling switch, which a game has off by default (bAllowHighDPIInGameMode,
// FSlateApplication::InitHighDPI) while the process still runs per-monitor.
static bool IsProcessPerMonitorDpiAware()
{
#if PLATFORM_WINDOWS
	PROCESS_DPI_AWARENESS Awareness = PROCESS_DPI_UNAWARE;
	return SUCCEEDED(GetProcessDpiAwareness(nullptr, &Awareness)) && Awareness == PROCESS_PER_MONITOR_DPI_AWARE;
#else
	return FPlatformApplicationMisc::IsHighDPIAwarenessEnabled();
#endif
}

// Shared displayxr::math (displayxr-common submodule, Source/ThirdParty).
// The headers carry their own extern "C" guards.

DEFINE_LOG_CATEGORY_STATIC(LogDisplayXRDevice, Log, All);

// 2D UI per eye tile — see Docs/DisplayXR/UICompositing.md. Read once at device
// creation (set it in DefaultEngine.ini [ConsoleVariables] or with -dpcvars).
static TAutoConsoleVariable<int32> CVarDisplayXRUIPerEyeTiles(
	TEXT("r.DisplayXR.UIPerEyeTiles"),
	1,
	TEXT("Game path: composite the window's 2D UI (UMG/Slate) into every eye tile, at the screen plane.\n")
	TEXT("1 (default): UE renders the atlas into its own render target, the tiles are copied into the swapchain image and the UI Slate paints is alpha-blended into each tile.\n")
	TEXT("0: v0.7.0 behaviour — UE renders straight into the swapchain image and Slate paints the window UI once across both tiles."),
	ECVF_ReadOnly);

// Instanced stereo (vr.InstancedStereo) workarounds — see Docs/DisplayXR/InstancedStereo.md.
// Read once at device creation (set it in DefaultEngine.ini [ConsoleVariables] or with -dpcvars).
static TAutoConsoleVariable<int32> CVarDisplayXRInstancedStereoWorkarounds(
	TEXT("r.DisplayXR.InstancedStereoWorkarounds"),
	1,
	TEXT("When the project is compiled with instanced stereo (vr.InstancedStereo=1), apply the engine workarounds the plugin knows about.\n")
	TEXT("1 (default): force r.SkyLight.RealTimeReflectionCapture=0 (UE 5.7's real-time sky-light capture takes a bitwise snapshot of the view and re-runs frustum setup on it, which double-releases the instanced-stereo culling frustum and crashes the game within seconds — verified with UE's own OpenXR plugin too; sky lights fall back to their captured cubemap) and r.Nanite.MultipleSceneViewsInOnePass=0 (UE 5.7's single-pass Nanite export writes the secondary eye's motion vectors using the primary view's viewport, so moving Nanite meshes shimmer in the right eye under TSR, Lumen, SSR and motion blur; Nanite draws one pass per eye instead).\n")
	TEXT("0: leave the engine alone."),
	ECVF_ReadOnly);

// Open on the 3D display (#93). Read when the game window is placed.
static TAutoConsoleVariable<int32> CVarDisplayXROpenOnDisplay(
	TEXT("r.DisplayXR.OpenOnDisplay"),
	1,
	TEXT("Packaged / standalone game: open the game window on the 3D display.\n")
	TEXT("1 (default): fullscreen modes are placed on the panel through GetHMDMonitorInfo, and a windowed game is moved onto the panel and centred once at start. Skipped when -WinX/-WinY is given, when the runtime did not confirm a 3D panel, or when the panel is the primary monitor.\n")
	TEXT("0: leave the window where Windows and UE put it."),
	ECVF_Default);

// Bring 3D back after a session loss. Read when the session is lost.
static TAutoConsoleVariable<int32> CVarDisplayXRRecoverAfterLoss(
	TEXT("r.DisplayXR.RecoverAfterLoss"),
	1,
	TEXT("After the runtime loses the session (for example the DisplayXR service stopped), the game renders 2D.\n")
	TEXT("1 (default): keep trying to bring 3D back with a new runtime instance and session: first after 2 s, then the wait doubles after each failed try, up to 30 s.\n")
	TEXT("0: stay 2D until the app is restarted."),
	ECVF_Default);

// TickLossRecovery: the wait before the first try, and its cap.
static constexpr double LossRecoveryFirstDelaySeconds = 2.0;
static constexpr double LossRecoveryMaxDelaySeconds = 30.0;

#include "Misc/ConfigCacheIni.h"

static bool IsOpenOnDisplayOn()
{
	return CVarDisplayXROpenOnDisplay.GetValueOnAnyThread() != 0;
}

// r.DisplayXR.OpenOnDisplay at PostConfigInit (SeedGameWindowPosition): the
// project's [ConsoleVariables] / [SystemSettings] values are not applied to
// console variables yet, so read them here, [ConsoleVariables] first: UE
// applies it after [SystemSettings], so it wins. From the first frame on the
// console variable alone decides.
static bool IsOpenOnDisplayOnAtStartup()
{
	if (!IsOpenOnDisplayOn())
	{
		return false;
	}
	if (GConfig)
	{
		for (const TCHAR* Section : {TEXT("ConsoleVariables"), TEXT("SystemSettings")})
		{
			FString Value;
			if (GConfig->GetString(Section, TEXT("r.DisplayXR.OpenOnDisplay"), Value, GEngineIni))
			{
				return FCString::Atoi(*Value) != 0;
			}
		}
	}
	return true;
}

// =============================================================================
// PIE-instrumentation helpers (Phase 1 of EditorPreviewNative.md investigation)
// Temporary: every log line below tagged [GAME]/[EDITOR]/[PIE] tells us which
// FDisplayXRDevice callbacks UE actually drives in editor PIE vs standalone.
// =============================================================================

static FORCEINLINE const TCHAR* WorldCtxTag()
{
#if WITH_EDITOR
	if (GIsPlayInEditorWorld) return TEXT("PIE");
	if (GIsEditor) return TEXT("EDITOR");
#endif
	return TEXT("GAME");
}

static FORCEINLINE const TCHAR* WorldTypeStr(EWorldType::Type T)
{
	switch (T)
	{
	case EWorldType::Game:          return TEXT("Game");
	case EWorldType::Editor:        return TEXT("Editor");
	case EWorldType::PIE:           return TEXT("PIE");
	case EWorldType::EditorPreview: return TEXT("EditorPreview");
	case EWorldType::GamePreview:   return TEXT("GamePreview");
	case EWorldType::GameRPC:       return TEXT("GameRPC");
	case EWorldType::Inactive:      return TEXT("Inactive");
	default:                        return TEXT("Unknown");
	}
}

// =============================================================================
// Windows WndProc subclass — drive live redraws during modal move/resize
// =============================================================================
//
// On Windows, a caption-bar drag or border-resize drag enters a modal loop in
// DefWindowProc (SC_MOVE / SC_SIZE) that blocks UE's main message pump. Without
// intervention the game thread is frozen, so ComputeViews never sees
// intermediate window rects — the off-axis frustum only catches up on mouse
// release, and resize-sizing of the atlas tiles only updates on mouse release.
//
// The reference test app cube_handle_d3d11_win (main.cpp:116-135) keeps
// rendering by leaving the window invalidated (no BeginPaint/EndPaint) and
// running RenderOneFrame synchronously from WM_PAINT inside the modal loop.
//
// Our port does the same, with a critical difference: UE's rendering is
// asynchronous (game thread queues draw commands for the render thread, which
// drives the compositor's swapchain Acquire/Release). Calling RedrawViewports
// alone is not enough — a second WM_PAINT can fire and Acquire the next
// swapchain image before the previous frame's Release has run, which corrupts
// the compositor's per-frame pairing. Synchronous completion via
// FlushRenderingCommands before returning keeps each paint an atomic frame.

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"

static WNDPROC  GDisplayXROrigWndProc = nullptr;
static HWND     GDisplayXRHookedHwnd = nullptr;
static bool     GDisplayXRInSizeMove = false;

static LRESULT CALLBACK DisplayXRSubclassedWndProc(HWND Hwnd, UINT Msg, WPARAM WParam, LPARAM LParam)
{
	switch (Msg)
	{
	case WM_ENTERSIZEMOVE:
		GDisplayXRInSizeMove = true;
		::InvalidateRect(Hwnd, nullptr, FALSE);
		break;

	case WM_EXITSIZEMOVE:
		GDisplayXRInSizeMove = false;
		break;

	case WM_SIZING:
	{
		// Bypass aspect-ratio enforcement. UE's FWindowsApplication (or the
		// DisplayXR/SR SDK runtime DLLs loaded into this process) handles
		// WM_SIZING by constraining the drag rect to a fixed aspect — even
		// with bShouldWindowPreserveAspectRatio=False in the project INI
		// (observed empirically: clean main still aspect-locks).
		//
		// Strategy: snapshot the user's actual drag rect, forward to the
		// original chain so UE keeps its internal state in sync, then overwrite
		// whatever aspect adjustment was applied. Return TRUE so Windows does
		// not also run DefWindowProc's handler.
		RECT* const pRect = reinterpret_cast<RECT*>(LParam);
		if (pRect)
		{
			const RECT UserRect = *pRect;
			if (GDisplayXROrigWndProc)
			{
				::CallWindowProcW(GDisplayXROrigWndProc, Hwnd, Msg, WParam, LParam);
			}
			*pRect = UserRect;
			return TRUE;
		}
		break;
	}

	case WM_PAINT:
		if (GDisplayXRInSizeMove && GEngine)
		{
			// Re-enter UE from inside the modal message loop. RedrawViewports
			// runs a viewport draw synchronously on this (main) thread, which
			// invokes SetupViewFamily on our FSceneViewExtension — ComputeViews
			// then sees the new HWND rect and rebuilds the projection.
			GEngine->RedrawViewports(false);
			// Wait for the render thread to fully consume the draw — this is
			// what makes each WM_PAINT atomic vs. the compositor's Acquire/
			// Release pairing. Without this, a second WM_PAINT acquires the
			// next swapchain image before the previous frame's Release has run,
			// leading to orphaned acquires and "ReleaseImage_RT: no image
			// acquired" errors after the drag ends.
			FlushRenderingCommands();
			// Stay invalidated so the modal loop keeps feeding us WM_PAINTs.
			::InvalidateRect(Hwnd, nullptr, FALSE);
			return 0; // deliberately skip UE's WM_PAINT (no BeginPaint → stays invalid)
		}
		break;

	case WM_NCDESTROY:
	{
		// Last message the window receives: unhook here so the globals never
		// name a dead HWND (a later install/remove would SetWindowLongPtr on a
		// handle Windows may have reused). Restore first, then forward.
		const WNDPROC Orig = GDisplayXROrigWndProc;
		if (Hwnd == GDisplayXRHookedHwnd)
		{
			if (Orig)
			{
				::SetWindowLongPtrW(Hwnd, GWLP_WNDPROC, (LONG_PTR)Orig);
			}
			GDisplayXROrigWndProc = nullptr;
			GDisplayXRHookedHwnd = nullptr;
			GDisplayXRInSizeMove = false;
		}
		return Orig
			? ::CallWindowProcW(Orig, Hwnd, Msg, WParam, LParam)
			: ::DefWindowProcW(Hwnd, Msg, WParam, LParam);
	}
	}

	return GDisplayXROrigWndProc
		? ::CallWindowProcW(GDisplayXROrigWndProc, Hwnd, Msg, WParam, LParam)
		: ::DefWindowProcW(Hwnd, Msg, WParam, LParam);
}

// Idempotent: a no-op when nothing is hooked, and it never touches a window
// that no longer exists.
static void DisplayXRRemoveWndProcHook()
{
	if (GDisplayXRHookedHwnd && GDisplayXROrigWndProc && ::IsWindow(GDisplayXRHookedHwnd))
	{
		::SetWindowLongPtrW(GDisplayXRHookedHwnd, GWLP_WNDPROC, (LONG_PTR)GDisplayXROrigWndProc);
	}
	GDisplayXROrigWndProc = nullptr;
	GDisplayXRHookedHwnd = nullptr;
	GDisplayXRInSizeMove = false;
}

static void DisplayXRInstallWndProcHook(HWND Hwnd)
{
	if (!Hwnd || GDisplayXRHookedHwnd == Hwnd) return;
	DisplayXRRemoveWndProcHook();
	GDisplayXROrigWndProc = (WNDPROC)::SetWindowLongPtrW(Hwnd, GWLP_WNDPROC, (LONG_PTR)DisplayXRSubclassedWndProc);
	GDisplayXRHookedHwnd = Hwnd;
}

#include "Windows/HideWindowsPlatformTypes.h"
#endif // PLATFORM_WINDOWS


// =============================================================================
// Constructor
// =============================================================================

// Instanced stereo is a cook-time shader decision (vr.InstancedStereo, baked into
// every shader as INSTANCED_STEREO); the stereo device is never consulted and
// cannot veto it. What the plugin can do is say what it supports and work around
// what the engine gets wrong. Runs once, at device creation, after the RHI is up
// (GMaxRHIShaderPlatform is valid here) and before any world — so before any sky
// light component registers. Details and evidence: Docs/DisplayXR/InstancedStereo.md.
static bool ApplyInstancedStereoWorkarounds(const FDisplayXRSession* Session)
{
	const UE::StereoRenderUtils::FStereoShaderAspects Aspects(GMaxRHIShaderPlatform);
	if (!Aspects.IsInstancedStereoEnabled())
	{
		return false;
	}

#if UE_VERSION_OLDER_THAN(5, 8, 0)
	const TCHAR* MultiViewport = Aspects.IsInstancedMultiViewportEnabled() ? TEXT("on") : TEXT("off");
#else
	// UE 5.8: instanced stereo is always the multi-viewport path; the separate
	// query is deprecated.
	const TCHAR* MultiViewport = TEXT("on");
#endif
	UE_LOG(LogDisplayXRDevice, Log,
		TEXT("[%s] Instanced stereo is compiled in (vr.InstancedStereo=1, multi-viewport %s). Both eyes render in one pass into the side-by-side atlas."),
		WorldCtxTag(), MultiViewport);

	// ISR draws exactly two eyes, side by side, both at Y = 0 (FSceneRenderer::
	// SetStereoViewport hard-codes MinY = 0 and pairs view N with view N+1).
	//
	// We now always render exactly two views (DisplayXRMaxSubmittedViews), so a
	// tile count above 2 is no longer a problem by itself: AdjustViewRect places
	// view 0 at column 0 and view 1 at column 1 of the mode's grid, which for
	// any layout with >= 2 COLUMNS is two side-by-side tiles at Y = 0 — exactly
	// what ISR draws. The one layout that still breaks it is a single-column,
	// multi-row (top/bottom) mode, where view 1 sits at Y = TileH.
	if (Session)
	{
		const FDisplayXRViewConfig VC = Session->GetViewConfig();
		if (VC.TileColumns < 2 && VC.GetTileCount() >= 2)
		{
			UE_LOG(LogDisplayXRDevice, Warning,
				TEXT("[%s] This display reports a %dx%d tile layout (%d tiles) — the two views we render stack vertically; instanced stereo only renders two side-by-side views at Y=0. Set vr.InstancedStereo=False for this display."),
				WorldCtxTag(), VC.TileColumns, VC.TileRows, VC.GetTileCount());
		}
	}

	if (CVarDisplayXRInstancedStereoWorkarounds.GetValueOnGameThread() == 0)
	{
		UE_LOG(LogDisplayXRDevice, Warning,
			TEXT("[%s] r.DisplayXR.InstancedStereoWorkarounds is 0: real-time sky-light capture stays on. UE 5.7 crashes within seconds under instanced stereo when a sky light has Real Time Capture enabled."),
			WorldCtxTag());
		return true;
	}

	// UE 5.7.4: ReflectionEnvironmentRealTimeCapture.cpp takes MainView.CreateSnapshot()
	// (an FMemory::Memcpy of the FViewInfo that nulls only the uniform-buffer refs),
	// sets StereoPass = eSSP_FULL and calls UpdateProjectionMatrix(), whose
	// SetupViewFrustum() assigns StereoCullingFrustum = nullptr on the snapshot.
	// That assignment releases a TSharedPtr the snapshot never owned, so the real
	// owners (the game-thread FSceneView and the FViewInfo) double-release it and
	// the process dies on whichever release lands on reused memory. The frustum
	// only exists under single-pass stereo, hence ISR-only. Reproduced with UE's
	// own OpenXRHMD plugin, so it is not ours to fix — but we can keep the path
	// from running. SetByCode outranks scalability / device-profile writes.
	IConsoleVariable* SkyCapture = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SkyLight.RealTimeReflectionCapture"));
	if (SkyCapture && SkyCapture->GetInt() != 0)
	{
		SkyCapture->Set(0, ECVF_SetByCode);
		UE_LOG(LogDisplayXRDevice, Warning,
			TEXT("[%s] Instanced stereo: forcing r.SkyLight.RealTimeReflectionCapture=0 for this process. UE 5.7's real-time sky-light capture double-releases the instanced-stereo culling frustum (bitwise view snapshot + UpdateProjectionMatrix) and crashes the game within seconds; sky lights fall back to their captured cubemap. r.DisplayXR.InstancedStereoWorkarounds 0 disables this. See Docs/DisplayXR/InstancedStereo.md."),
			WorldCtxTag());
	}

	// UE 5.7.4: with r.Nanite.MultipleSceneViewsInOnePass=1 (the default) Nanite draws both
	// eyes in a single pass over the whole family rect, and the depth/velocity export
	// (NaniteExportGBuffer.usf, "Emit Scene Depth/Resolve/Velocity") reconstructs each
	// pixel's position with the Common.ush helpers SvPositionToWorld() and
	// SvPositionToScreenPosition(). Those read the *primary* view's uniform buffer, so
	// secondary-eye pixels are converted in the primary eye's viewport and get garbage
	// motion vectors. Everything that consumes velocity — TSR, Lumen reflections, SSR,
	// motion blur — then shimmers in the right eye on moving Nanite meshes, while static
	// geometry (which writes no velocity) is clean. Using the ResolvedView helpers instead
	// does not fix it: ViewSizeAndInvSize is not a per-view uniform buffer member
	// (SceneView.h:913-914), so the secondary eye still gets the primary's rect size.
	// Drawing the views in separate Nanite passes avoids the whole path. ISR itself stays
	// on, so only Nanite pays for the extra pass. See Docs/DisplayXR/InstancedStereo.md.
	IConsoleVariable* NaniteOnePass = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Nanite.MultipleSceneViewsInOnePass"));
	if (NaniteOnePass && NaniteOnePass->GetInt() != 0)
	{
		NaniteOnePass->Set(0, ECVF_SetByCode);
		UE_LOG(LogDisplayXRDevice, Warning,
			TEXT("[%s] Instanced stereo: forcing r.Nanite.MultipleSceneViewsInOnePass=0 for this process. UE 5.7's single-pass Nanite path writes the secondary eye's motion vectors using the primary view's viewport, which makes moving Nanite meshes shimmer in the right eye under every temporal effect; Nanite now draws one pass per eye. r.DisplayXR.InstancedStereoWorkarounds 0 disables this. See Docs/DisplayXR/InstancedStereo.md."),
			WorldCtxTag());
	}
	return true;
}

FDisplayXRDevice::FDisplayXRDevice(const FAutoRegister& AutoRegister, FDisplayXRSession* InSession)
	: FHeadMountedDisplayBase(nullptr)
	, FSceneViewExtensionBase(AutoRegister)
	, Session(InSession)
{
	bUIPerEyeTiles = CVarDisplayXRUIPerEyeTiles.GetValueOnGameThread() != 0;
	// Same conditions as UsesUIPerEyeTiles(), with the compositor's own
	// (Windows, D3D12) in place of the compositor, which does not exist yet.
	// Must not change later: see GetStereoLayers(). The editor keeps UE's
	// default (its preview has its own hand-off).
	bDebugCanvasInUILayer = PLATFORM_WINDOWS
		&& bUIPerEyeTiles
		&& !GIsEditor
		&& GDynamicRHI && RHIGetInterfaceType() == ERHIInterfaceType::D3D12
		&& !FDisplayXRPlatform::bRequestSharedTextureBinding
		&& !FDisplayXRCompositor::WantsArrayCopyPath();
	if (bDebugCanvasInUILayer)
	{
		DebugCanvasLayers = MakeUnique<FDisplayXRDebugCanvasLayers>();
	}
	UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] DisplayXR Device: Created (UI per eye tile: %s, debug text in the UI layer: %s)"),
		WorldCtxTag(), bUIPerEyeTiles ? TEXT("on") : TEXT("off"), bDebugCanvasInUILayer ? TEXT("yes") : TEXT("no"));

	bInstancedStereoCompiledIn = ApplyInstancedStereoWorkarounds(InSession);
}

bool FDisplayXRDevice::UsesUIPerEyeTiles() const
{
	// Editor texture mode has its own atlas hand-off, and the IPC array-copy
	// path copies the tiles at release time out of the texture UE rendered —
	// both keep the v0.7.0 flow.
	return bUIPerEyeTiles
		&& !FDisplayXRPlatform::bRequestSharedTextureBinding
		&& Compositor.IsValid()
		&& !Compositor->UsesArrayCopyPath();
}

IStereoLayers* FDisplayXRDevice::GetStereoLayers()
{
	// UE draws the debug canvas (AddOnScreenDebugMessage, stat text, the
	// console) through the device's stereo layers whenever it has any
	// (FDebugCanvasDrawer::InitDebugCanvas). FHeadMountedDisplayBase supplies
	// FDefaultStereoLayers, which renders that canvas as a face-locked quad
	// 1 m in front of the camera and 1.2 m wide (GetDebugCanvasLayerDesc):
	// right for a headset, but on a 3D display it floats in front of the
	// screen, far too large. FDisplayXRDebugCanvasLayers only records the
	// layer, and RenderTexture_RenderThread composites its texture flat into
	// every tile at the screen plane, like UMG.
	//
	// Not nullptr: without stereo layers UE paints the canvas straight into
	// the window target, writing colour but no alpha, so the per-eye
	// composite would add it to the scene (shadows and backgrounds vanish).
	// The layer texture carries alpha.
	//
	// The answer must not change while the game runs: the canvas only
	// destroys its layer through GetStereoLayers(). Hence the latch.
	//
	// UStereoLayerComponent quads are not drawn in this mode.
	if (DebugCanvasLayers)
	{
		return DebugCanvasLayers.Get();
	}
	return FHeadMountedDisplayBase::GetStereoLayers();
}

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <shellscalingapi.h>
#include "Windows/HideWindowsPlatformTypes.h"
#pragma comment(lib, "Shcore.lib")
#endif
#include "Widgets/SWindow.h"

// The scale Windows applies to UI on the monitor the game window is on
// (3.0 on a 300% panel).
static float GetGameWindowMonitorScale()
{
#if PLATFORM_WINDOWS
	if (GEngine && GEngine->GameViewport)
	{
		const TSharedPtr<SWindow> Window = GEngine->GameViewport->GetWindow();
		if (Window.IsValid() && Window->GetNativeWindow().IsValid())
		{
			const HWND Hwnd = (HWND)Window->GetNativeWindow()->GetOSWindowHandle();
			UINT DpiX = 0, DpiY = 0;
			if (Hwnd && SUCCEEDED(GetDpiForMonitor(MonitorFromWindow(Hwnd, MONITOR_DEFAULTTONEAREST), MDT_EFFECTIVE_DPI, &DpiX, &DpiY)) && DpiX > 0)
			{
				return DpiX / 96.0f;
			}
		}
	}
#endif
	return 1.0f;
}

FIntPoint FDisplayXRDevice::GetIdealDebugCanvasRenderTargetSize() const
{
	// UGameViewportClient::Draw lays the debug canvas out in this size whenever
	// stereo is on, then scales it to the layer texture, which is
	// viewport-sized. The base 1024x1024 would stretch the text. The layer
	// canvas runs at DPI scale 1, so dividing by a DPI scale sets the text
	// size. UE's own DPI scale is 1 in a game unless the project turns high
	// DPI on (bAllowHighDPIInGameMode), and DisplayXRCore makes the process
	// per-monitor DPI-aware, so Windows no longer enlarges the game either:
	// on a 300% panel the text would be a third of its usual size. So use the
	// panel's own UI scale when it is larger.
	if (bDebugCanvasInUILayer && GEngine && GEngine->GameViewport && GEngine->GameViewport->Viewport)
	{
		const FIntPoint Size = GEngine->GameViewport->Viewport->GetSizeXY();
		const float DPIScale = FMath::Max3(GEngine->GameViewport->GetDPIScale(), GetGameWindowMonitorScale(), 0.1f);
		if (Size.X > 0 && Size.Y > 0)
		{
			return FIntPoint(FMath::Max(FMath::RoundToInt(Size.X / DPIScale), 1), FMath::Max(FMath::RoundToInt(Size.Y / DPIScale), 1));
		}
	}
	return FHeadMountedDisplayBase::GetIdealDebugCanvasRenderTargetSize();
}

FDisplayXRDevice::~FDisplayXRDevice()
{
#if PLATFORM_WINDOWS
	DisplayXRRemoveWndProcHook();
#endif
	UE_LOG(LogDisplayXRDevice, Log, TEXT("DisplayXR Device: Destroyed"));
}

// =============================================================================
// IXRTrackingSystem
// =============================================================================

FName FDisplayXRDevice::GetSystemName() const
{
	return FName(TEXT("DisplayXR"));
}

int32 FDisplayXRDevice::GetXRSystemFlags() const
{
	return 0;
}

bool FDisplayXRDevice::EnumerateTrackedDevices(TArray<int32>& OutDevices, EXRTrackedDeviceType Type)
{
	if (Type == EXRTrackedDeviceType::Any || Type == EXRTrackedDeviceType::HeadMountedDisplay)
	{
		OutDevices.Add(IXRTrackingSystem::HMDDeviceId);
		return true;
	}
	return false;
}

bool FDisplayXRDevice::GetCurrentPose(int32 DeviceId, FQuat& OutOrientation, FVector& OutPosition)
{
	// Return false: we're a display device, not a head-mounted tracker.
	// Returning true with identity would lock the camera to face forward,
	// overriding mouse rotation. Same statement as IsHeadTrackingAllowed --
	// keep the two in step.
	return false;
}

bool FDisplayXRDevice::IsHeadTrackingAllowed() const
{
	// See the header: FHeadMountedDisplayBase would answer IsStereoEnabled() ||
	// IsHeadTrackingEnforced(), and our IsStereoEnabled() is true whenever 3D runs, so games would
	// read "the HMD owns the camera". A fixed display does not. Skipping the base class
	// still honours vr.HeadTracking.bEnforced for anyone who wants those paths back.
	return IsHeadTrackingEnforced();
}

float FDisplayXRDevice::GetWorldToMetersScale() const
{
	return 100.0f;
}

FTransform FDisplayXRDevice::GetTrackingToWorldTransform() const
{
	return FTransform(PlayerViewRotation_GameThread.Quaternion(), PlayerViewLocation_GameThread);
}

void FDisplayXRDevice::GetHandTrackingState(UObject* WorldContext, const EXRSpaceType XRSpaceType,
	const EControllerHand Hand, FXRHandTrackingState& HandTrackingState)
{
	// Mirrors FOpenXRHMD::GetHandTrackingState, against our own IHandTracker.
	HandTrackingState.bValid = false;
	HandTrackingState.DeviceName = GetSystemName();
	HandTrackingState.ApplicationInstanceID = FApp::GetInstanceId();
	HandTrackingState.XRSpaceType = XRSpaceType;
	HandTrackingState.Hand = Hand;
	HandTrackingState.TrackingStatus = ETrackingStatus::NotTracked;

	if (Hand != EControllerHand::Left && Hand != EControllerHand::Right)
	{
		return;
	}
	FDisplayXRHandTracking* HandTracker = FDisplayXRCoreModule::GetHandTracker();
	if (!HandTracker || !HandTracker->IsHandTrackingStateValid())
	{
		return;
	}
	bool bTracked = false;
	HandTrackingState.bValid = HandTracker->GetAllKeypointStatesInSpace(Hand, XRSpaceType,
		HandTrackingState.HandKeyLocations, HandTrackingState.HandKeyRotations,
		HandTrackingState.HandKeyRadii, bTracked);
	if (HandTrackingState.bValid)
	{
		HandTrackingState.TrackingStatus = bTracked ? ETrackingStatus::Tracked : ETrackingStatus::NotTracked;
	}
}

void FDisplayXRDevice::ResetOrientationAndPosition(float Yaw)
{
}

void FDisplayXRDevice::OnBeginPlay(FWorldContext& InWorldContext)
{
	UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] OnBeginPlay: ContextWorldType=%s pieInstance=%d"),
		WorldCtxTag(), WorldTypeStr(InWorldContext.WorldType), InWorldContext.PIEInstance);
	GLog->Flush();
	FHeadMountedDisplayBase::OnBeginPlay(InWorldContext);
}

// =============================================================================
// IHeadMountedDisplay
// =============================================================================

bool FDisplayXRDevice::IsHMDConnected()
{
	return Session && Session->IsActive();
}

bool FDisplayXRDevice::IsHMDEnabled() const
{
	return true;
}

void FDisplayXRDevice::EnableHMD(bool bEnable)
{
}

bool FDisplayXRDevice::GetHMDMonitorInfo(MonitorInfo& MonitorDesc)
{
	// UE asks this when it sizes the game window (FSceneViewport::ResizeFrame,
	// after it has set the new window mode). With the panel's desktop rect here
	// a fullscreen or windowed-fullscreen window goes onto the 3D display at
	// the panel's own size (#93): a lower resolution would not match the weave.
	// UE applies the rect in windowed mode too, so it is left empty there
	// (PlaceGameWindowOnDisplay moves a windowed game), and also in the
	// editor, when the runtime did not confirm a 3D panel, when the process is
	// not DPI aware (the rect is in physical pixels), or when
	// r.DisplayXR.OpenOnDisplay is 0.
	MonitorDesc = MonitorInfo();
	const FDisplayXRDesktopPlacement P = FDisplayXRPlatform::GetDesktopPlacement();
	TSharedPtr<SWindow> Window = (GEngine && GEngine->GameViewport) ? GEngine->GameViewport->GetWindow() : nullptr;
	const bool bFullscreenWindow = Window.IsValid() && Window->GetWindowMode() != EWindowMode::Windowed;
	if (!GIsEditor && CVarDisplayXROpenOnDisplay.GetValueOnAnyThread() != 0
		&& bFullscreenWindow && IsProcessPerMonitorDpiAware()
		&& P.bHasFullInfo && P.bPanelConfirmed)
	{
		MonitorDesc.MonitorName = P.DeviceName;
		MonitorDesc.DesktopX = P.Origin.X;
		MonitorDesc.DesktopY = P.Origin.Y;
		MonitorDesc.ResolutionX = MonitorDesc.WindowSizeX = P.Size.X;
		MonitorDesc.ResolutionY = MonitorDesc.WindowSizeY = P.Size.Y;
		// UE applies the rect only when DesktopX/Y > 0 or when told to test the
		// resolution. A panel left of or above the primary has a negative offset.
		MonitorDesc.bShouldTestResolution = true;
	}
	return true;
}

bool FDisplayXRDevice::bSeededGameWindowPosition = false;

void FDisplayXRDevice::SeedGameWindowPosition()
{
#if PLATFORM_WINDOWS
	// UGameEngine::CreateGameWindow creates the game window centred on the
	// primary monitor and shows it; only the first ResizeFrame then moves it to
	// the HMD monitor (GetHMDMonitorInfo), so it flashed on the primary first.
	// -WinX/-WinY are the only position CreateGameWindow takes, so seed them
	// with the panel origin before it runs. A game's own -WinX/-WinY win.
	if (GIsEditor || IsRunningCommandlet() || !IsOpenOnDisplayOnAtStartup() || !IsProcessPerMonitorDpiAware())
	{
		return;
	}
	int32 Unused = 0;
	if (FParse::Value(FCommandLine::Get(), TEXT("WinX="), Unused) || FParse::Value(FCommandLine::Get(), TEXT("WinY="), Unused))
	{
		return;
	}
	const FDisplayXRDesktopPlacement P = FDisplayXRPlatform::GetDesktopPlacement();
	if (!P.bHasFullInfo || !P.bPanelConfirmed || P.bIsPrimary)
	{
		return;
	}
	FCommandLine::Append(*FString::Printf(TEXT(" -WinX=%d -WinY=%d"), P.Origin.X, P.Origin.Y));
	bSeededGameWindowPosition = true;
	UE_LOG(LogDisplayXRDevice, Log, TEXT("Open on the 3D display: the game window is created on the panel at %d,%d (-WinX/-WinY seeded)"),
		P.Origin.X, P.Origin.Y);
#endif
}

void FDisplayXRDevice::PlaceGameWindowOnDisplay()
{
#if PLATFORM_WINDOWS
	if (GIsEditor)
	{
		WindowPlacementStage = 2;
		return;
	}
	TSharedPtr<SWindow> Window = (GEngine && GEngine->GameViewport) ? GEngine->GameViewport->GetWindow() : nullptr;
	if (!Window.IsValid() || !Window->IsVisible())
	{
		return; // not shown yet: try again next frame
	}

	if (WindowPlacementStage >= 2)
	{
		// Later switches into windowed fullscreen: UE puts the window on the
		// panel (ResizeFrame, GetHMDMonitorInfo), and when it came from a
		// monitor with another scale, UE 5.7 then applies Windows' suggested
		// rect for the DPI change, which resizes it off the panel. Fit it back
		// once per switch, after the change has settled.
		if (Window->GetWindowMode() != EWindowMode::WindowedFullscreen)
		{
			FullscreenFitFrames = 0;
			bFullscreenFitDone = false;
			return;
		}
		if (bFullscreenFitDone || ++FullscreenFitFrames < 10)
		{
			return;
		}
		bFullscreenFitDone = true;
		const FDisplayXRDesktopPlacement Panel = FDisplayXRPlatform::GetDesktopPlacement();
		if (!IsOpenOnDisplayOn() || !IsProcessPerMonitorDpiAware() || !Panel.bHasFullInfo || !Panel.bPanelConfirmed)
		{
			return;
		}
		const FVector2D PanelOrigin(Panel.Origin.X, Panel.Origin.Y);
		const FVector2D PanelSize(Panel.Size.X, Panel.Size.Y);
		const FVector2D Pos = Window->GetPositionInScreen();
		const FVector2D Size = Window->GetSizeInScreen();
		if (!Pos.Equals(PanelOrigin, 0.5f) || !Size.Equals(PanelSize, 0.5f))
		{
			Window->ReshapeWindow(PanelOrigin, PanelSize);
			UE_LOG(LogDisplayXRDevice, Log, TEXT("Open on the 3D display: windowed fullscreen was %.0fx%.0f at %.0f,%.0f: fitted to the panel"),
				Size.X, Size.Y, Pos.X, Pos.Y);
		}
		return;
	}

	const FDisplayXRDesktopPlacement P = FDisplayXRPlatform::GetDesktopPlacement();
	auto Finish = [this](const FString& Why)
	{
		UE_LOG(LogDisplayXRDevice, Log, TEXT("Open on the 3D display: %s"), *Why);
		WindowPlacementStage = 2;
	};

	if (WindowPlacementStage == 0)
	{
		int32 Unused = 0;
		// A seeded window is already on the panel: finish its placement.
		if (!bSeededGameWindowPosition && !IsOpenOnDisplayOn())
		{
			return Finish(TEXT("off (r.DisplayXR.OpenOnDisplay 0)"));
		}
		if (Window->GetWindowMode() == EWindowMode::WindowedFullscreen && P.bHasFullInfo && P.bPanelConfirmed
			&& IsProcessPerMonitorDpiAware())
		{
			// UE already put it on the panel (GetHMDMonitorInfo). Moving there
			// from a monitor with another DPI makes Windows send a DPI change,
			// and UE resizes the window by the DPI ratio: step 2 checks it.
			bWindowPlacementFillsPanel = true;
			WindowPlacementStage = 1;
			WindowPlacementFramesLeft = 10;
			return;
		}
		if (Window->GetWindowMode() != EWindowMode::Windowed)
		{
			return Finish(TEXT("fullscreen window: UE places it from GetHMDMonitorInfo"));
		}
		if (!bSeededGameWindowPosition
			&& (FParse::Value(FCommandLine::Get(), TEXT("WinX="), Unused) || FParse::Value(FCommandLine::Get(), TEXT("WinY="), Unused)))
		{
			return Finish(TEXT("-WinX/-WinY given: the window stays where the command line put it"));
		}
		if (!IsProcessPerMonitorDpiAware())
		{
			// The runtime's rect is in physical pixels; a DPI-unaware process
			// would place the window wrong on a mixed-DPI desktop.
			return Finish(TEXT("the process is not per-monitor DPI-aware: the window stays where it opened"));
		}
		if (!P.bHasOrigin)
		{
			return Finish(TEXT("the runtime gave no panel position"));
		}
		if (P.bHasFullInfo && !P.bPanelConfirmed)
		{
			return Finish(TEXT("the runtime did not confirm a 3D panel: the window stays where it opened"));
		}
		if (P.bHasFullInfo && P.bIsPrimary)
		{
			return Finish(TEXT("the panel is the primary monitor: the window already opens there"));
		}
		const FVector2D Pos = Window->GetPositionInScreen();
		const FVector2D Size = Window->GetSizeInScreen();
		const FVector2D Centre = Pos + Size * 0.5f;
		const bool bOnPanel = P.bHasFullInfo && Centre.X >= P.Origin.X && Centre.Y >= P.Origin.Y
			&& Centre.X < P.Origin.X + P.Size.X && Centre.Y < P.Origin.Y + P.Size.Y;
		if (bSeededGameWindowPosition && bOnPanel)
		{
			// Created on the panel (seeded -WinX/-WinY): no DPI change to wait
			// for, only the fit and centring of step 2. (Not when something
			// else placed it, such as a saved window position.)
			WindowPlacementStage = 1;
			WindowPlacementFramesLeft = 1;
			return;
		}
		if (bOnPanel)
		{
			return Finish(TEXT("the window is already on the panel"));
		}

		// Step 1: put the window on the panel. Windows then sends the panel's
		// DPI change, and UE rescales the window for it.
		Window->MoveWindowTo(FVector2D(P.Origin.X, P.Origin.Y));
		UE_LOG(LogDisplayXRDevice, Log, TEXT("Open on the 3D display: moved the window from %.0f,%.0f onto the panel at %d,%d"),
			Pos.X, Pos.Y, P.Origin.X, P.Origin.Y);
		if (!P.bHasFullInfo)
		{
			return Finish(TEXT("done (runtime without the panel size: no centring)"));
		}
		WindowPlacementStage = 1;
		WindowPlacementFramesLeft = 10;
		return;
	}

	// Step 2: once the DPI change has settled.
	if (--WindowPlacementFramesLeft > 0)
	{
		return;
	}
	const FVector2D PanelOrigin(P.Origin.X, P.Origin.Y);
	const FVector2D PanelSize(P.Size.X, P.Size.Y);

	if (bWindowPlacementFillsPanel)
	{
		// A windowed-fullscreen window must cover exactly the panel.
		if (Window->GetWindowMode() != EWindowMode::WindowedFullscreen)
		{
			return Finish(TEXT("the window mode changed: placement stopped"));
		}
		const FVector2D Pos = Window->GetPositionInScreen();
		const FVector2D Size = Window->GetSizeInScreen();
		if (Pos.Equals(PanelOrigin, 0.5f) && Size.Equals(PanelSize, 0.5f))
		{
			return Finish(TEXT("windowed fullscreen covers the panel"));
		}
		Window->ReshapeWindow(PanelOrigin, PanelSize);
		return Finish(FString::Printf(TEXT("windowed fullscreen was %.0fx%.0f at %.0f,%.0f after the DPI change: fitted to the panel"),
			Size.X, Size.Y, Pos.X, Pos.Y));
	}

	// Windowed: fit the window, frame included, into the panel's work area
	// (no taskbar, title bar on screen) and centre it there.
	if (Window->GetWindowMode() != EWindowMode::Windowed)
	{
		return Finish(TEXT("the window mode changed: placement stopped"));
	}
	FVector2D WorkOrigin = PanelOrigin;
	FVector2D WorkSize = PanelSize;
	FVector2D FrameTopLeft(0.0f, 0.0f);     // frame thickness left and above the client area
	FVector2D FrameTotal(0.0f, 0.0f);       // left + right, top + bottom
	const TSharedPtr<FGenericWindow> Native = Window->GetNativeWindow();
	if (HWND Hwnd = Native.IsValid() ? (HWND)Native->GetOSWindowHandle() : nullptr)
	{
		const RECT PanelRect = {P.Origin.X, P.Origin.Y, P.Origin.X + P.Size.X, P.Origin.Y + P.Size.Y};
		MONITORINFO MI = {};
		MI.cbSize = sizeof(MI);
		if (HMONITOR Monitor = ::MonitorFromRect(&PanelRect, MONITOR_DEFAULTTONULL))
		{
			if (::GetMonitorInfoW(Monitor, &MI))
			{
				WorkOrigin = FVector2D(MI.rcWork.left, MI.rcWork.top);
				WorkSize = FVector2D(MI.rcWork.right - MI.rcWork.left, MI.rcWork.bottom - MI.rcWork.top);
			}
		}
		RECT WindowRect = {};
		RECT ClientRect = {};
		POINT ClientTopLeft = {0, 0};
		if (::GetWindowRect(Hwnd, &WindowRect) && ::GetClientRect(Hwnd, &ClientRect) && ::ClientToScreen(Hwnd, &ClientTopLeft))
		{
			FrameTopLeft = FVector2D(ClientTopLeft.x - WindowRect.left, ClientTopLeft.y - WindowRect.top);
			FrameTotal = FVector2D((WindowRect.right - WindowRect.left) - ClientRect.right,
				(WindowRect.bottom - WindowRect.top) - ClientRect.bottom);
		}
	}
	// SWindow positions and sizes are the client area's.
	const FVector2D Size = Window->GetClientSizeInScreen();
	const FVector2D MaxSize = FVector2D::Max(WorkSize - FrameTotal, FVector2D(1.0f, 1.0f));
	const FVector2D NewSize(FMath::Min(Size.X, MaxSize.X), FMath::Min(Size.Y, MaxSize.Y));
	const FVector2D Outer = NewSize + FrameTotal;
	const FVector2D NewPos = WorkOrigin + FVector2D::Max((WorkSize - Outer) * 0.5f, FVector2D::ZeroVector) + FrameTopLeft;
	if (!NewSize.Equals(Size, 0.5f))
	{
		Window->ReshapeWindow(NewPos, NewSize);
	}
	else
	{
		Window->MoveWindowTo(NewPos);
	}
	Finish(FString::Printf(TEXT("window %.0fx%.0f centred on the panel '%s' at %.0f,%.0f"),
		NewSize.X, NewSize.Y, *P.DeviceName, NewPos.X, NewPos.Y));
#else
	WindowPlacementStage = 2;
#endif
}

void FDisplayXRDevice::GetFieldOfView(float& InOutHFOVInDegrees, float& InOutVFOVInDegrees) const
{
}

void FDisplayXRDevice::SetInterpupillaryDistance(float NewInterpupillaryDistance)
{
}

float FDisplayXRDevice::GetInterpupillaryDistance() const
{
	return 6.3f;
}

bool FDisplayXRDevice::IsChromaAbCorrectionEnabled() const
{
	return false;
}

IHeadMountedDisplay* FDisplayXRDevice::GetHMDDevice()
{
	return this;
}

bool FDisplayXRDevice::GetHMDDistortionEnabled(EShadingPath ShadingPath) const
{
	return false;
}

// =============================================================================
// IStereoRendering
// =============================================================================

bool FDisplayXRDevice::IsStereoUnavailable() const
{
	return bStereoUnavailable.Load();
}

bool FDisplayXRDevice::IsStereoEnabled() const
{
	// On while 3D can run, as before. Off when it cannot: with the compositor
	// unable to start or the session lost nothing reaches the display, and UE
	// would keep rendering two views into a target nobody presents (a black
	// window). Off, UE renders a plain 2D view (see ShouldUseSeparateRenderTarget).
	return !IsStereoUnavailable();
}

bool FDisplayXRDevice::EnableStereo(bool stereo)
{
	const bool bStereoOn = IsStereoEnabled();
	UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] EnableStereo(%d) -> %d"), WorldCtxTag(), stereo ? 1 : 0, bStereoOn ? 1 : 0);
	GLog->Flush();
	return bStereoOn;
}

void FDisplayXRDevice::AdjustViewRect(const int32 ViewIndex, int32& X, int32& Y, uint32& SizeX, uint32& SizeY) const
{
	// Window-relative tile dims per the multiview-tiling spec (canvas = window
	// client area for handle apps): V_w = canvas_w * view_scale_x, V_h =
	// canvas_h * view_scale_y. Tiles live in the top-left of the panel-sized
	// swapchain image; the runtime's compositor reads tiles at the same
	// window-based offsets (it calls GetClientRect(app_hwnd) itself every
	// frame). CalculateRenderTargetSize stays panel-sized — changing UE's
	// logical RT size was the source of the prior eye-content bleed, not the
	// tile offsets themselves.
	// Editor in-tab texture mode (#38): UE renders into the viewport's OWN
	// render target (no separate swapchain RT — see ShouldUseSeparateRenderTarget),
	// so tiles derive from the INCOMING viewport dims. Those equal the proxy
	// window's client rect (the proxy is glued over this exact viewport), which
	// is what the compositor's ComputeTileDims measures for the submitted
	// imageRect — so the atlas copy in PostRenderViewFamily and the runtime's
	// sample rects stay aligned without depending on CacheWindowSize timing.
	if (FDisplayXRPlatform::bRequestSharedTextureBinding)
	{
		// Single source of truth for the tile math: the published zone size
		// (the proxy window's client rect, forced to EVEN dims at creation).
		// The compositor's ComputeTileDims measures the same rect via
		// GetClientRect, so with even dims RoundToInt(W*0.5) is exact on both
		// sides — no 1px divergence between UE's rendered tiles, the copy, and
		// the submitted imageRects (divergence = one eye samples the other's
		// edge). Falls back to the incoming viewport dims before the proxy
		// exists; always clamped into the incoming rect so views never exceed
		// the viewport's own render target.
		uint32 BaseW = SizeX, BaseH = SizeY;
		uint32 ZoneW = 0, ZoneH = 0;
		if (FDisplayXRPlatform::GetEditorZoneSize(ZoneW, ZoneH))
		{
			BaseW = FMath::Min(ZoneW, SizeX);
			BaseH = FMath::Min(ZoneH, SizeY);
		}
		const int32 Cols = FMath::Max(CachedViewConfig.TileColumns, 1);
		const int32 Rows = FMath::Max(CachedViewConfig.TileRows, 1);
		int32 TileW = FMath::Max(1, FMath::RoundToInt(BaseW * CachedViewConfig.ScaleX));
		int32 TileH = FMath::Max(1, FMath::RoundToInt(BaseH * CachedViewConfig.ScaleY));
		TileW = FMath::Min(TileW, (int32)SizeX / Cols);
		TileH = FMath::Min(TileH, (int32)SizeY / Rows);
		X = (ViewIndex % Cols) * TileW;
		Y = (ViewIndex / Cols) * TileH;
		SizeX = TileW;
		SizeY = TileH;
		FDisplayXRPlatform::SetViewCanvasSize(BaseW, BaseH); // camera rig fov reference rect
		return;
	}

	CacheWindowSize();
	// Window-relative tile dims (both paths). The IPC array copy + projection use
	// the SAME window-relative dims (compositor's ComputeTileDims, same HWND), so
	// the content aspect tracks the window → correct under resize (like the cube),
	// while the array slice stays fixed-size so it never trips needs_scale.
	int32 TileW = FMath::Max(1, FMath::RoundToInt(CachedWindowW * CachedViewConfig.ScaleX));
	int32 TileH = FMath::Max(1, FMath::RoundToInt(CachedWindowH * CachedViewConfig.ScaleY));

	const int32 Cols = FMath::Max(CachedViewConfig.TileColumns, 1);
	if (UsesUIPerEyeTiles())
	{
		// Per-eye UI: UE's atlas target is window-sized (CalculateRenderTargetSize)
		// while the tile dims above come from the overlay HWND. The two are
		// measured separately and disagree for one frame on a resize (the overlay
		// grows first, the target reallocates next frame), so keep the views
		// inside the incoming target rect -- never render off the RT.
		const int32 Rows = FMath::Max(CachedViewConfig.TileRows, 1);
		TileW = FMath::Max(1, FMath::Min(TileW, (int32)SizeX / Cols));
		TileH = FMath::Max(1, FMath::Min(TileH, (int32)SizeY / Rows));
	}
	const int32 Col = ViewIndex % Cols;
	const int32 Row = ViewIndex / Cols;
	X = Col * TileW;
	Y = Row * TileH;
	SizeX = TileW;
	SizeY = TileH;
	FDisplayXRPlatform::SetViewCanvasSize(CachedWindowW, CachedWindowH); // camera rig fov reference rect
}

FMatrix FDisplayXRDevice::GetStereoProjectionMatrix(const int32 ViewIndex) const
{
	if (ViewIndex >= 0 && ViewIndex < CachedViews.Num())
	{
		return CachedViews[ViewIndex].ProjectionMatrix;
	}
	return CachedCenter.ProjectionMatrix;
}

void FDisplayXRDevice::CalculateStereoViewOffset(const int32 ViewIndex, FRotator& ViewRotation,
	const float WorldToMeters, FVector& ViewLocation)
{
	if (ViewIndex >= 0 && ViewIndex < CachedViews.Num())
	{
		ViewLocation += ViewRotation.Quaternion().RotateVector(CachedViews[ViewIndex].Offset);
	}
	else if (ViewIndex == eSSE_MONOSCOPIC)
	{
		// The engine's monoscopic view. Under single-pass stereo,
		// FSceneView::SetupViewFrustum builds the culling frustum for BOTH eyes
		// from this offset and GetStereoProjectionMatrix(eSSE_MONOSCOPIC). This
		// used to be a no-op, leaving the culling apex at the camera while the
		// eyes sit elsewhere (metres behind it on a display-centric rig).
		ViewLocation += ViewRotation.Quaternion().RotateVector(CachedCenter.Offset);
	}
}

int32 FDisplayXRDevice::GetDesiredNumberOfViews(bool bStereoRequested) const
{
	if (!bStereoRequested)
	{
		return 1;
	}
	// VIEWS, not tiles — this is how many UE scene views we ask the engine to
	// render, and it must equal what the compositor submits to xrEndFrame. We
	// begin the session on PRIMARY_STEREO, which is exactly 2 views and refuses
	// more (see DisplayXRMaxSubmittedViews in DisplayXRSession.h).
	//
	// This used to be FMath::Max(CachedViewConfig.GetViewCount(), 2) — the
	// active mode's TILE count — which is what made the render loop N-wide and
	// would submit viewCount=4 in a 4-tile mode. The tile geometry is still
	// honoured by AdjustViewRect, so on such a mode UE paints tiles 0 and 1 of
	// that mode's grid and the runtime's under-submit contract composites it.
	//
	// UE also requires at least 2 views when stereo is enabled, so the 2D
	// (1-tile) mode keeps rendering 2 UE views; the compositor still submits a
	// single view's content there (GetSubmittedViewCount; view 1 repeats it).
	return DisplayXRMaxSubmittedViews;
}

TSharedPtr<IStereoRendering, ESPMode::ThreadSafe> FDisplayXRDevice::GetStereoRenderingDevice()
{
	return SharedThis(this);
}

IStereoRenderTargetManager* FDisplayXRDevice::GetRenderTargetManager()
{
	return this;
}

// =============================================================================
// FXRRenderTargetManager
// =============================================================================

bool FDisplayXRDevice::ShouldUseSeparateRenderTarget() const
{
	// 3D unavailable: no separate target, so FSceneViewport frees it and UE
	// renders straight into its own back buffer (UE's OpenXRHMD ties this to
	// IsStereoEnabled the same way).
	if (IsStereoUnavailable())
	{
		return false;
	}

	// Editor in-tab texture mode (#38): NO separate render target. Slate takes
	// the stereo-composite path for any window whose backing viewport has
	// UseSeparateRenderTarget() && IsStereoscopic3D() — it renders the ENTIRE
	// window's UI into GetViewportRenderTargetTexture() (our swapchain!) and
	// expects RenderTexture_RenderThread to composite it back. In "Selected
	// Viewport" PIE that window is the main editor frame, so the editor UI
	// stomped the atlas and the DP wove menu bars (proven via
	// DisplayXR.CaptureAtlas). With false, UE renders the SBS atlas into the
	// viewport's OWN target and PostRenderViewFamily copies it into the
	// swapchain — one extra copy, editor-only. Game path keeps zero-copy.
	const bool bSeparate = !FDisplayXRPlatform::bRequestSharedTextureBinding;

	return bSeparate;
}

FDisplayXRDevice::EAtlasTarget FDisplayXRDevice::ChooseAtlasTarget(TArray<FTextureRHIRef>& OutSwapchainImages) const
{
	// Editor in-tab texture mode: refuse. FSceneViewport's allocation sites run
	// REGARDLESS of ShouldUseSeparateRenderTarget, and a successful allocation
	// here parks the viewport on a separate RT anyway — which starves Slate
	// presents (the window only repaints on input) and re-opens the
	// stereo-composite trap. Leaving it to the engine keeps the viewport on its
	// normal window-backed target; PostRenderViewFamily copies the atlas out of it.
	if (FDisplayXRPlatform::bRequestSharedTextureBinding)
	{
		return EAtlasTarget::EngineDefault;
	}

	// Compositor not ready yet: a transient target of ours until it is.
	if (!Compositor.IsValid() || !Compositor->IsReady())
	{
		return EAtlasTarget::OwnTarget;
	}

	// Per-eye UI: UE renders the atlas into its own target (window-sized — see
	// CalculateRenderTargetSize). PostRenderViewFamily copies the tiles into an
	// acquired swapchain image and RenderTexture_RenderThread composites the UI
	// Slate paints into that target.
	if (UsesUIPerEyeTiles())
	{
		return EAtlasTarget::OwnTarget;
	}

	if (!Compositor->GetSwapchainImagesRHI(OutSwapchainImages) || OutSwapchainImages.Num() == 0)
	{
		return EAtlasTarget::OwnTarget;
	}
	return EAtlasTarget::Swapchain;
}

// Force B8G8R8A8 for our own target so it matches the swapchain format
// (GetActualColorSwapchainFormat) instead of the engine's back-buffer default.
static FRHITextureCreateDesc DisplayXROwnAtlasDesc(uint32 SizeX, uint32 SizeY, uint32 NumMips, uint32 NumSamples,
	ETextureCreateFlags Flags, ETextureCreateFlags TargetableTextureFlags)
{
	return FRHITextureCreateDesc::Create2D(TEXT("DisplayXRAtlas"), SizeX, SizeY, PF_B8G8R8A8)
		.SetNumMips(NumMips)
		.SetNumSamples(NumSamples)
		.SetFlags(Flags | TargetableTextureFlags | ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::ShaderResource)
		.SetInitialState(ERHIAccess::SRVMask);
}

#if UE_VERSION_OLDER_THAN(5, 8, 0)
bool FDisplayXRDevice::AllocateRenderTargetTexture(uint32 Index, uint32 SizeX, uint32 SizeY, uint8 Format,
	uint32 NumMips, ETextureCreateFlags Flags, ETextureCreateFlags TargetableTextureFlags,
	FTextureRHIRef& OutTargetableTexture, FTextureRHIRef& OutShaderResourceTexture, uint32 NumSamples)
{
	// Singular allocator: UE calls it when AllocateRenderTargetTextures returns
	// false. Editor in-tab texture mode refuses here too (see ChooseAtlasTarget).
	if (FDisplayXRPlatform::bRequestSharedTextureBinding)
	{
		return false;
	}

	OutTargetableTexture = OutShaderResourceTexture =
		RHICreateTexture(DisplayXROwnAtlasDesc(SizeX, SizeY, NumMips, NumSamples, Flags, TargetableTextureFlags));

	UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] AllocateRenderTargetTexture (singular fallback) %ux%u fmt=%d"),
		WorldCtxTag(), SizeX, SizeY, (int)PF_B8G8R8A8);
	GLog->Flush();

	return OutTargetableTexture.IsValid();
}

bool FDisplayXRDevice::AllocateRenderTargetTextures(uint32 SizeX, uint32 SizeY, uint8 Format,
	uint32 NumLayers, ETextureCreateFlags Flags, ETextureCreateFlags TargetableTextureFlags,
	TArray<FTextureRHIRef>& OutTargetableTextures,
	TArray<FTextureRHIRef>& OutShaderResourceTextures, uint32 NumSamples)
{
	TArray<FTextureRHIRef> Wrapped;
	const EAtlasTarget Target = ChooseAtlasTarget(Wrapped);
	if (Target == EAtlasTarget::OwnTarget && UsesUIPerEyeTiles() && Compositor.IsValid() && Compositor->IsReady())
	{
		UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] AllocateRenderTargetTextures -> own atlas RT (UI per eye tile), %ux%u"),
			WorldCtxTag(), SizeX, SizeY);
	}
	if (Target != EAtlasTarget::Swapchain)
	{
		// EngineDefault: UE's own target. OwnTarget: the singular allocator above.
		return false;
	}

	OutTargetableTextures = Wrapped;
	OutShaderResourceTextures = Wrapped;

	UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] AllocateRenderTargetTextures -> %d swapchain images (%ux%u)"),
		WorldCtxTag(), Wrapped.Num(), SizeX, SizeY);
	return true;
}
#else
bool FDisplayXRDevice::AllocateRenderTargetTextures(FRHICommandListBase& RHICmdList, uint32 SizeX, uint32 SizeY,
	uint8 Format, uint32 NumLayers, ETextureCreateFlags Flags, ETextureCreateFlags TargetableTextureFlags,
	TArray<FTextureRHIRef>& OutTargetableTextures,
	TArray<FTextureRHIRef>& OutShaderResourceTextures, uint32 NumSamples)
{
	// UE 5.8 has no singular allocator to fall back on: when it gets false it
	// makes a target in the back-buffer format. So make our own target here,
	// exactly as the singular allocator did on 5.7.
	TArray<FTextureRHIRef> Wrapped;
	switch (ChooseAtlasTarget(Wrapped))
	{
	case EAtlasTarget::EngineDefault:
		return false;

	case EAtlasTarget::OwnTarget:
	{
		FTextureRHIRef Texture = RHICmdList.CreateTexture(
			DisplayXROwnAtlasDesc(SizeX, SizeY, 1, NumSamples, Flags, TargetableTextureFlags));
		if (!Texture.IsValid())
		{
			return false;
		}
		OutTargetableTextures = { Texture };
		OutShaderResourceTextures = { Texture };
		UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] AllocateRenderTargetTextures -> own atlas RT %ux%u fmt=%d%s"),
			WorldCtxTag(), SizeX, SizeY, (int)PF_B8G8R8A8, UsesUIPerEyeTiles() ? TEXT(" (UI per eye tile)") : TEXT(""));
		return true;
	}

	case EAtlasTarget::Swapchain:
	default:
		OutTargetableTextures = Wrapped;
		OutShaderResourceTextures = Wrapped;
		UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] AllocateRenderTargetTextures -> %d swapchain images (%ux%u)"),
			WorldCtxTag(), Wrapped.Num(), SizeX, SizeY);
		return true;
	}
}
#endif

int32 FDisplayXRDevice::AcquireColorTexture()
{
	check(IsInGameThread());
	if (!Compositor.IsValid() || !Compositor->IsReady()) return -1;
	// Per-eye UI: UE renders into its own target; the swapchain image is
	// acquired on the render thread when the atlas is copied over.
	if (UsesUIPerEyeTiles()) return -1;
	return Compositor->AcquireImage_GameThread();
}

EPixelFormat FDisplayXRDevice::GetActualColorSwapchainFormat() const
{
	return PF_B8G8R8A8;
}

bool FDisplayXRDevice::GetUITargetSize(const FViewport& Viewport, uint32& OutW, uint32& OutH) const
{
	// Measure UE's OWN window, not the bound overlay CacheWindowSize() prefers:
	// the runtime sizes that overlay from what we render, so driving the target
	// off it is a feedback loop (observed oscillating 1920<->3840 with no user
	// resize, tripping the D3D12 scissor ensure). UE's window is also exactly
	// the rect Slate lays the UI out in and clips it to, which is what this
	// target has to match.
	// The viewport's own size, which is the window client area Slate lays the UI
	// out in and clips it to — no HWND involved. Deliberately not
	// CacheWindowSize(): it prefers the compositor's bound overlay, whose size
	// the runtime derives from what we render (a feedback loop), and it reads
	// GameHWND, which UpdateGameWindow clears on frames that carry no viewport
	// widget. Both made the target alternate between window and panel size every
	// few frames, reallocating constantly and tripping D3D12's scissor ensure.
	const FIntPoint Size = Viewport.GetSizeXY();
	if (Size.X <= 0 || Size.Y <= 0)
	{
		OutW = OutH = 0;
		return false;
	}

	// Never exceed the swapchain: the tiles are sub-rects of it and the copy
	// clamps to both extents anyway.
	const uint32 MaxW = Compositor.IsValid() ? Compositor->GetSwapchainWidth() : 0;
	const uint32 MaxH = Compositor.IsValid() ? Compositor->GetSwapchainHeight() : 0;
	OutW = MaxW ? FMath::Min((uint32)Size.X, MaxW) : (uint32)Size.X;
	OutH = MaxH ? FMath::Min((uint32)Size.Y, MaxH) : (uint32)Size.Y;
	return true;
}

void FDisplayXRDevice::CalculateRenderTargetSize(const FViewport& Viewport, uint32& InOutSizeX, uint32& InOutSizeY)
{
	// Editor in-tab texture mode: leave the size alone. The viewport renders
	// into its own window-sized target on the normal Slate paint path; any
	// stereo-driven resize here half-engages the separate-RT machinery, which
	// stalls Slate invalidation (the scene only renders when Slate paints) and
	// starves the whole preview.
	if (FDisplayXRPlatform::bRequestSharedTextureBinding)
	{
		return;
	}

	// Per-eye UI: UE's own atlas target must be WINDOW-sized. Slate paints the
	// window UI with a window-sized projection but the target's full extent as
	// the viewport, while its clipping scissors stay in window pixels — on a
	// panel-sized target the UI comes out stretched by extent/window and clipped
	// to the top-left window rect, so only the UI's top-left quarter is ever
	// drawn (1920x1080 window on a 3840x2160 panel) and no source rect can
	// recover the rest. With target == window the UI is painted 1:1 and complete.
	// The tiles (window x view_scale, top-left) always fit inside it and keep
	// their rects, so AdjustViewRect and the swapchain copy are unchanged.
	if (UsesUIPerEyeTiles() && Compositor->IsReady())
	{
		uint32 UIW = 0, UIH = 0;
		if (GetUITargetSize(Viewport, UIW, UIH))
		{
			InOutSizeX = UIW;
			InOutSizeY = UIH;
			return;
		}
		// Falling through to the panel-sized target below means Slate clips the
		// UI to the window rect inside a larger target and only its top-left
		// part reaches the tiles. Should not happen — the viewport always knows
		// its size — so say so rather than degrade silently.
		UE_LOG(LogDisplayXRDevice, Warning,
			TEXT("[%s] Per-eye UI: viewport reported no size; the atlas target stays panel-sized and the UI will be clipped"),
			WorldCtxTag());
	}

	// When compositor is ready we render directly into swapchain images, which
	// are at full display resolution (e.g. 3840x2160). Tiles are sub-rects.
	if (Compositor.IsValid() && Compositor->IsReady())
	{
		const uint32 SwW = Compositor->GetSwapchainWidth();
		const uint32 SwH = Compositor->GetSwapchainHeight();
		if (SwW && SwH)
		{
			InOutSizeX = SwW;
			InOutSizeY = SwH;
		}
	}
	else
	{
		InOutSizeX = CachedViewConfig.GetAtlasW();
		InOutSizeY = CachedViewConfig.GetAtlasH();
		if (InOutSizeX == 0) InOutSizeX = 1920;
		if (InOutSizeY == 0) InOutSizeY = 1080;
	}

}

bool FDisplayXRDevice::NeedReAllocateViewportRenderTarget(const FViewport& Viewport)
{
	// Editor in-tab texture mode: no separate RT, so no reallocation ever.
	if (FDisplayXRPlatform::bRequestSharedTextureBinding)
	{
		return false;
	}

	// One-shot reallocation trigger when the compositor transitions to ready,
	// so UE re-runs AllocateRenderTargetTextures with the swapchain-backed array.
	if (Compositor.IsValid() && Compositor->IsReady() && bSwapchainRTReallocPending)
	{
		bSwapchainRTReallocPending = false;
		UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] NeedReAllocateViewportRenderTarget -> true (compositor became ready)"), WorldCtxTag());
		GLog->Flush();
		return true;
	}

	const FIntPoint RenderTargetSize = Viewport.GetRenderTargetTextureSizeXY();
	uint32 NewSizeX = 0, NewSizeY = 0;
	CalculateRenderTargetSize(Viewport, NewSizeX, NewSizeY);
	const bool bNeed = (NewSizeX != (uint32)RenderTargetSize.X || NewSizeY != (uint32)RenderTargetSize.Y);
	if (bNeed)
	{
		UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] NeedReAllocateViewportRenderTarget -> true (size %dx%d -> %ux%u)"),
			WorldCtxTag(), RenderTargetSize.X, RenderTargetSize.Y, NewSizeX, NewSizeY);
		GLog->Flush();
	}
	return bNeed;
}

void FDisplayXRDevice::CacheWindowSize() const
{
	// Default to DisplayXR panel dims so downstream math always has a valid pair.
	const FDisplayXRDisplayInfo DI = Session ? Session->GetDisplayInfo() : FDisplayXRDisplayInfo();
	uint32 W = DI.DisplayPixelWidth  > 0 ? (uint32)DI.DisplayPixelWidth  : 1920;
	uint32 H = DI.DisplayPixelHeight > 0 ? (uint32)DI.DisplayPixelHeight : 1080;

#if PLATFORM_WINDOWS
	// Measure the BOUND window (overlay) once the compositor exists — under the
	// shell the runtime sizes it to the workspace window, so UE renders at the
	// workspace size and content tracks a resize. Falls back to UE's own window
	// (GameHWND) before the compositor/overlay exists.
	HWND MeasureHWND = (HWND)GameHWND;
	if (Compositor.IsValid() && Compositor->GetBoundHWND())
	{
		MeasureHWND = (HWND)Compositor->GetBoundHWND();
	}
	if (MeasureHWND)
	{
		RECT rc = {};
		if (::GetClientRect(MeasureHWND, &rc))
		{
			const int32 RectW = rc.right  - rc.left;
			const int32 RectH = rc.bottom - rc.top;
			if (RectW > 0 && RectH > 0)
			{
				// Clamp to panel size: user dragging larger than the panel would
				// ask the compositor to crop a region bigger than the swapchain,
				// which isn't allocated for that size (spec: swapchain is worst-
				// case sized at init and never reallocated).
				W = FMath::Min<uint32>((uint32)RectW, W);
				H = FMath::Min<uint32>((uint32)RectH, H);
			}
		}
	}
#endif

	CachedWindowW = W;
	CachedWindowH = H;
}

static TSharedPtr<SWidget> GetTopMostWidget(TSharedPtr<SWidget> Widget)
{
	if (!Widget.IsValid())
	{
		return {};
	}
	TSharedPtr<SWidget> Parent = Widget->GetParentWidget();
	if (Parent.IsValid())
	{
		return GetTopMostWidget(Parent);
	}
	return Widget;
}

#if UE_VERSION_OLDER_THAN(5, 8, 0)
void FDisplayXRDevice::UpdateViewport(bool bUseSeparateRenderTarget, const FViewport& Viewport, SViewport* ViewportWidget)
{
	FXRRenderTargetManager::UpdateViewport(bUseSeparateRenderTarget, Viewport, ViewportWidget);
	UpdateGameWindow(ViewportWidget);
}
#endif

bool FDisplayXRDevice::OnStartGameFrame(FWorldContext& WorldContext)
{
	// 3D came back after a loss (TickLossRecovery, last frame). Stereo turns on
	// here, before this frame's viewport draw picks its render target.
	if (bStereoResumePending)
	{
		bStereoResumePending = false;
		if (Compositor)
		{
			bStereoUnavailable.Store(false);
			UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] DisplayXR Device: 3D is back — rendering stereo again"), WorldCtxTag());
		}
	}

	// Open on the 3D display (#93), on every engine version. Placed before
	// UpdateGameWindow, as on 5.7, where UpdateGameWindow runs later in the
	// frame (UpdateViewport, at the viewport draw).
	PlaceGameWindowOnDisplay();

#if !UE_VERSION_OLDER_THAN(5, 8, 0)
	// UE 5.8 no longer calls IStereoRenderTargetManager::UpdateViewport, which
	// is where this device found the game window, created the compositor and
	// ticked it (#92). Do the same at the start of each world tick, for that
	// world's own game viewport: a game or PIE world has one, the editor world
	// does not. Same gate as 5.7's call: a viewport that allows stereo.
	UGameViewportClient* Client = WorldContext.GameViewport;
	FSceneViewport* Viewport = Client ? Client->GetGameViewport() : nullptr;
	if (!Viewport || !Viewport->IsStereoRenderingAllowed())
	{
		return false;
	}
	// 5.7 called UpdateViewport only from a viewport draw, so the window was
	// always up. A world can tick before that: wait for the native window, or
	// the one-shot compositor creation would run without a window handle.
	TSharedPtr<SWindow> Window = Client->GetWindow();
	if (!Window.IsValid() || !Window->GetNativeWindow().IsValid())
	{
		return false;
	}
	TSharedPtr<SViewport> Widget = Client->GetGameViewportWidget();
	UpdateGameWindow(Widget.Get());
#endif
	return false;
}

void FDisplayXRDevice::UpdateGameWindow(SViewport* ViewportWidget)
{
	// Resolve the game window HWND from the viewport widget chain. Cached on the
	// device so ComputeViews can re-query window rect each frame for window-
	// relative Kooima math.
	void* WindowHandle = nullptr;
	if (ViewportWidget)
	{
		TSharedPtr<SWidget> WindowWidget = GetTopMostWidget(ViewportWidget->GetParentWidget());
		if (WindowWidget.IsValid())
		{
			SWindow* WindowPtr = static_cast<SWindow*>(WindowWidget.Get());
			if (WindowPtr->GetNativeWindow().IsValid())
			{
				WindowHandle = WindowPtr->GetNativeWindow()->GetOSWindowHandle();
			}
		}
	}
	GameHWND = WindowHandle;

#if PLATFORM_WINDOWS
	// Install a WndProc subclass on the game window so we can:
	//   - keep UE ticking during an interactive move/resize modal loop (WM_PAINT),
	//   - bypass aspect-ratio constraint applied by UE / runtime DLLs on WM_SIZING.
	// Not between a play-session end and the next start: the hook belongs to
	// the session's window and was removed at ShutdownCompositorForSessionEnd.
	if (GameHWND && !bWndProcHookSuppressed)
	{
		DisplayXRInstallWndProcHook((HWND)GameHWND);
	}
#endif

	// Deferred compositor creation: create the compositor (which owns session
	// creation with graphics binding) once we have D3D device and game window HWND.
	if (Session && !Compositor && !bCompositorCreationAttempted)
	{
		bCompositorCreationAttempted = true;

		// One-shot: no compositor now means no 3D until the next re-arm (or,
		// after a loss, until TickLossRecovery brings it back). Say so to UE
		// (IsStereoEnabled) so it renders 2D instead of two views nobody
		// presents.
		if (TryCreateCompositor(WindowHandle))
		{
			// The editor's next play session started on a session that works.
			bLossRecoveryArmed = false;
		}
		else
		{
			bStereoUnavailable.Store(true);
			UE_LOG(LogDisplayXRDevice, Warning, TEXT("[%s] DisplayXR Device: 3D could not start — rendering 2D"), WorldCtxTag());
		}
	}

	// Lost session (the compositor thread has parked): tear down, render 2D.
	if (Compositor && Session && Session->IsSessionLost())
	{
		ShutdownCompositorAfterSessionLoss();
	}

	// After a loss: try to bring 3D back.
	TickLossRecovery(WindowHandle);

	// Tick compositor for deferred swapchain creation
	if (Compositor)
	{
		Compositor->Tick();
	}
}

bool FDisplayXRDevice::TryCreateCompositor(void* WindowHandle)
{
	// HWND selection: editor native-PIE sets FDisplayXRPlatform::
	// OverrideCompositorHWND to a raw-Win32 mirror so the runtime has a
	// dedicated window to target, independent of the PIE viewport (which
	// is embedded in the editor). Game mode leaves the override null and
	// uses the viewport-widget HWND UpdateGameWindow resolved.
	if (FDisplayXRPlatform::OverrideCompositorHWND)
	{
		WindowHandle = FDisplayXRPlatform::OverrideCompositorHWND;
		UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] UpdateGameWindow: using OverrideCompositorHWND=%p"),
			WorldCtxTag(), WindowHandle);
	}

	// Get D3D device and command queue from UE's RHI
	void* D3DDevice = GDynamicRHI ? GDynamicRHI->RHIGetNativeDevice() : nullptr;
	void* CommandQueue = GDynamicRHI ? GDynamicRHI->RHIGetNativeGraphicsQueue() : nullptr;

	if (D3DDevice && WindowHandle)
	{
		Compositor = MakeUnique<FDisplayXRCompositor>(Session);
		if (!Compositor->Initialize(WindowHandle, D3DDevice, CommandQueue))
		{
			UE_LOG(LogDisplayXRDevice, Warning, TEXT("[%s] DisplayXR Device: Compositor initialization failed"), WorldCtxTag());
			Compositor.Reset();
		}
	}
	return Compositor.IsValid();
}

void FDisplayXRDevice::TickLossRecovery(void* WindowHandle)
{
	if (!bLossRecoveryArmed || Compositor || !Session || bBetweenPlaySessions)
	{
		return;
	}
	// No window to bind this frame: wait for one, and keep a finished
	// instance for then.
	if (!WindowHandle && !FDisplayXRPlatform::OverrideCompositorHWND)
	{
		return;
	}

	const double Now = FPlatformTime::Seconds();
	switch (Session->PollInstanceRecreate())
	{
	case FDisplayXRSession::EInstanceRecreate::Running:
		return;

	case FDisplayXRSession::EInstanceRecreate::Idle:
		if (Now < LossRecoveryNextTime)
		{
			return;
		}
		if (Session->BeginInstanceRecreate())
		{
			UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] DisplayXR Device: trying to bring 3D back (new runtime instance and session)"),
				WorldCtxTag());
			return;
		}
		break;

	case FDisplayXRSession::EInstanceRecreate::Ready:
		// The session is created with the compositor, as at startup: on this
		// thread, with the game's D3D device and window. One-shot creation
		// stays latched; recovery owns the retries.
		bCompositorCreationAttempted = true;
		if (TryCreateCompositor(WindowHandle))
		{
			bLossRecoveryArmed = false;
			bStereoResumePending = true;
			LossRecoveredTime = Now;
			UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] DisplayXR Device: new runtime instance and session running; stereo resumes next frame"),
				WorldCtxTag());
			return;
		}
		UE_LOG(LogDisplayXRDevice, Warning, TEXT("[%s] DisplayXR Device: new runtime instance, but 3D could not start on it"), WorldCtxTag());
		break;

	case FDisplayXRSession::EInstanceRecreate::Failed:
		UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] DisplayXR Device: the runtime gave no new instance"), WorldCtxTag());
		break;
	}

	LossRecoveryDelay = FMath::Min(LossRecoveryDelay * 2.0, LossRecoveryMaxDelaySeconds);
	LossRecoveryNextTime = Now + LossRecoveryDelay;
	UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] DisplayXR Device: still 2D; next try in %.0f s"), WorldCtxTag(), LossRecoveryDelay);
}

void FDisplayXRDevice::ShutdownCompositorForSessionEnd()
{
	check(IsInGameThread());

	// Stay disarmed: creation only re-opens at RearmCompositorCreation(), so a
	// trailing UpdateGameWindow during teardown cannot bind a new compositor to a
	// window that is about to be destroyed. The same holds for loss recovery.
	bCompositorCreationAttempted = true;
	bBetweenPlaySessions = true;
	bStereoResumePending = false;

#if PLATFORM_WINDOWS
	// The move/resize subclass was installed on the session's window (in the
	// editor: UE's own editor window, or the PIE window). Take it off now so it
	// does not keep re-entering RedrawViewports on that window after PIE, and
	// keep it off until RearmCompositorCreation. The destructor's removal stays
	// as the fallback; removal is idempotent.
	bWndProcHookSuppressed = true;
	DisplayXRRemoveWndProcHook();
#endif

	if (!Compositor)
	{
		return;
	}

	UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] ShutdownCompositorForSessionEnd: tearing down compositor"),
		WorldCtxTag());
	GLog->Flush();

	// UE's viewport render targets ARE the OpenXR swapchain images (zero-copy
	// handoff), so the render thread must be idle before the compositor
	// destroys the swapchain underneath them.
	FlushRenderingCommands();

	Compositor.Reset();

	// The XrSession outlives the play session, still bound to a window that is
	// about to be destroyed. Park view location until the next rebind so the
	// next Play doesn't render camera jumps off the zombie binding.
	if (Session)
	{
		Session->ParkForRebind();
	}

	// The wrapped swapchain textures we handed UE are gone; make the next
	// compositor's readiness re-trigger AllocateRenderTargetTextures.
	bSwapchainRTReallocPending = true;
	CachedWindowW = 0;
	CachedWindowH = 0;

	// Render thread is idle (flushed above): drop any swapchain image still
	// waiting for its UI composite — the swapchain it belongs to is gone.
	PendingUI_RT.Reset();
}

void FDisplayXRDevice::ShutdownCompositorAfterSessionLoss()
{
	check(IsInGameThread());

	UE_LOG(LogDisplayXRDevice, Warning, TEXT("[%s] DisplayXR session lost: tearing down the compositor, rendering 2D"),
		WorldCtxTag());
	GLog->Flush();

	// As at session end: the render thread must be idle before the swapchain
	// goes away under UE's viewport targets, and it must have dropped any image
	// still waiting for its UI composite.
	FlushRenderingCommands();
	PendingUI_RT.Reset();

	// Stops and joins the (parked) compositor thread, destroys the swapchain
	// and the overlay window. Only then is the session destroyed: no frame call
	// can race it (OpenXR: destroy a session that is lost).
	Compositor.Reset();
	Session->DestroySession();

	// Same bookkeeping as ShutdownCompositorForSessionEnd. Creation stays
	// latched (bCompositorCreationAttempted), so the one-shot path builds no
	// new compositor for this run; IsStereoUnavailable keeps stereo and the
	// separate render target off from this frame on.
	bSwapchainRTReallocPending = true;
	CachedWindowW = 0;
	CachedWindowH = 0;
	bStereoUnavailable.Store(true);
	bStereoResumePending = false;

	if (Session->IsInstanceLost())
	{
		UE_LOG(LogDisplayXRDevice, Warning,
			TEXT("[%s] The runtime instance was lost (did the DisplayXR service stop?)"), WorldCtxTag());
	}

	// Under the shell the module's window hider keeps UE's own window clipped
	// to nothing for the whole run, so a 2D fallback would never be seen: exit
	// instead. (A lost service is the usual cause, and the shell exits on that
	// too.)
	if (!FPlatformMisc::GetEnvironmentVariable(TEXT("DISPLAYXR_WORKSPACE_SESSION")).IsEmpty())
	{
		UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] Workspace session lost: requesting app exit"), WorldCtxTag());
		FPlatformMisc::RequestExit(false);
		return;
	}

	if (CVarDisplayXRRecoverAfterLoss.GetValueOnGameThread() == 0)
	{
		UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] r.DisplayXR.RecoverAfterLoss is 0: 2D until the app is restarted"), WorldCtxTag());
		return;
	}

	// Arm TickLossRecovery. A loss soon after the last recovery keeps growing
	// the wait instead of starting over, so a runtime that keeps failing is not
	// re-created every few seconds.
	const double Now = FPlatformTime::Seconds();
	const bool bFlapping = LossRecoveredTime >= 0.0 && Now - LossRecoveredTime < LossRecoveryMaxDelaySeconds;
	LossRecoveryDelay = bFlapping
		? FMath::Min(FMath::Max(LossRecoveryDelay, LossRecoveryFirstDelaySeconds) * 2.0, LossRecoveryMaxDelaySeconds)
		: LossRecoveryFirstDelaySeconds;
	LossRecoveryNextTime = Now + LossRecoveryDelay;
	bLossRecoveryArmed = true;
	UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] DisplayXR Device: rendering 2D; trying to bring 3D back in %.0f s"),
		WorldCtxTag(), LossRecoveryDelay);
}

void FDisplayXRDevice::RearmCompositorCreation()
{
	check(IsInGameThread());

	// Re-arm even if a compositor somehow survived: UpdateGameWindow only builds
	// one when the pointer is null, so this cannot double-create.
	bCompositorCreationAttempted = false;
	// The new attempt decides again whether 3D can start.
	bStereoUnavailable.Store(false);
	// The next UpdateGameWindow re-installs the move/resize subclass on the new
	// session's window.
	bWndProcHookSuppressed = false;
	// A loss recovery the last play session left armed resumes now, and tries
	// at once if the one-shot creation above finds no instance to build on.
	bBetweenPlaySessions = false;
	LossRecoveryNextTime = 0.0;

	UE_LOG(LogDisplayXRDevice, Log, TEXT("[%s] RearmCompositorCreation: deferred compositor creation re-armed"),
		WorldCtxTag());
	GLog->Flush();
}

void FDisplayXRDevice::RenderTexture_RenderThread(FRDGBuilder& GraphBuilder, FRDGTextureRef BackBuffer,
	FRDGTextureRef SrcTexture, FVector2f WindowSize) const
{
	// Slate calls this after painting the window's 2D UI into SrcTexture (the
	// viewport render target) — the stereo-composite path in
	// FSlateRHIRenderer::DrawWindow_RenderThread.
	//
	// Per-eye UI path (Docs/DisplayXR/UICompositing.md): SrcTexture is UE's own
	// window-sized atlas RT, holding only the premultiplied UI now that
	// PostRenderViewFamily has copied the tiles out and cleared it. Scale the UI
	// into every eye tile and release the swapchain image it left pending.
	//
	// Zero-copy path (r.DisplayXR.UIPerEyeTiles 0): nothing pending, and the
	// image was already released in PostRenderViewFamily — no-op, as in v0.7.0.
	if (!PendingUI_RT.IsValid())
	{
		return;
	}

	FDisplayXRCompositor* Comp = Compositor.Get();
	if (!Comp || !SrcTexture)
	{
		PendingUI_RT.Reset();
		return;
	}

	FRDGTextureRef DstRDG = RegisterExternalTexture(GraphBuilder, PendingUI_RT.Swapchain.GetReference(), TEXT("DisplayXRSwapchainDst"));
	const FDisplayXRFrameLayout Layout = PendingUI_RT.Layout;

	// The target is window-sized here (CalculateRenderTargetSize), so Slate
	// painted the UI 1:1 and the whole texture is the UI layer.
	const FIntRect UIRect(FIntPoint::ZeroValue, SrcTexture->Desc.Extent);

	FXRCopyTextureOptions Options(GMaxRHIFeatureLevel);
	Options.LoadAction = ERenderTargetLoadAction::ELoad;
	Options.BlendMod = EXRCopyTextureBlendModifier::PremultipliedAlphaBlend;
	for (const FIntRect& Tile : PendingUI_RT.TileRects)
	{
		if (!Tile.IsEmpty())
		{
			AddXRCopyTexturePass(GraphBuilder, RDG_EVENT_NAME("DisplayXRUIToEyeTile"),
				SrcTexture, UIRect, DstRDG, Tile, Options);
		}
	}

	// The debug canvas on top, from its own viewport-sized texture: drawn by
	// Slate before this call, premultiplied, with alpha. See GetStereoLayers().
	if (FRHITexture* DebugCanvasRHI = DebugCanvasLayers ? DebugCanvasLayers->GetDebugCanvasTexture_RenderThread() : nullptr)
	{
		FRDGTextureRef DebugCanvas = RegisterExternalTexture(GraphBuilder, DebugCanvasRHI, TEXT("DisplayXRDebugCanvas"));
		const FIntRect DebugRect(FIntPoint::ZeroValue, DebugCanvas->Desc.Extent);
		for (const FIntRect& Tile : PendingUI_RT.TileRects)
		{
			if (!Tile.IsEmpty())
			{
				AddXRCopyTexturePass(GraphBuilder, RDG_EVENT_NAME("DisplayXRDebugCanvasToEyeTile"),
					DebugCanvas, DebugRect, DstRDG, Tile, Options);
			}
		}
	}

	FRHITexture* DstRHI = PendingUI_RT.Swapchain.GetReference();
	GraphBuilder.AddPass(
		RDG_EVENT_NAME("DisplayXR_ReleaseSwapchain"),
		ERDGPassFlags::NeverCull,
		[Comp, DstRHI, Layout](FRHICommandListImmediate& RHICmdList)
		{
			Comp->ReleaseImage_RenderThread(RHICmdList, DstRHI, Layout);
		});
	PendingUI_RT.Reset();
}

// Acquire a swapchain image and copy this frame's atlas — the union of the
// family's view rects, exactly the tile region UE wrote (AdjustViewRect math) —
// from the texture UE rendered into it. Same rect on both sides: tiles sit at
// identical offsets in UE's target and in the swapchain, matching the imageRects
// the compositor submits. Returns false when no image could be acquired.
static bool CopyAtlasToSwapchain(FDisplayXRCompositor* Comp, FRDGBuilder& GraphBuilder,
	const FSceneViewFamily& InViewFamily, FRHITexture* SrcTextureRHI,
	FTextureRHIRef& OutDst, FIntRect& OutAtlasRect, TArray<FIntRect>& OutTileRects, int32& OutIdx)
{
	// Events + xr calls + atomics only — thread-agnostic despite the name;
	// the engine does not acquire for us on these paths.
	OutIdx = Comp->AcquireImage_GameThread();
	if (OutIdx < 0) return false;
	OutDst = Comp->GetSwapchainImageRHI(OutIdx);
	if (!OutDst.IsValid()) return false;

	const FIntRect Bounds(0, 0,
		FMath::Min<int32>(SrcTextureRHI->GetSizeX(), OutDst->GetSizeX()),
		FMath::Min<int32>(SrcTextureRHI->GetSizeY(), OutDst->GetSizeY()));

	OutAtlasRect = FIntRect(0, 0, 0, 0);
	OutTileRects.Reset();
	for (const FSceneView* View : InViewFamily.Views)
	{
		if (View)
		{
			FIntRect Tile = View->UnscaledViewRect;
			Tile.Clip(Bounds);
			OutTileRects.Add(Tile);
			OutAtlasRect.Union(Tile);
		}
	}
	if (OutAtlasRect.IsEmpty()) return false;

	FRDGTextureRef SrcRDG = GraphBuilder.FindExternalTexture(SrcTextureRHI);
	if (!SrcRDG)
	{
		SrcRDG = RegisterExternalTexture(GraphBuilder, SrcTextureRHI, TEXT("DisplayXRAtlasSrc"));
	}
	FRDGTextureRef DstRDG = RegisterExternalTexture(GraphBuilder, OutDst.GetReference(), TEXT("DisplayXRSwapchainDst"));

	FXRCopyTextureOptions Options(GMaxRHIFeatureLevel);
	Options.LoadAction = ERenderTargetLoadAction::ELoad;
	Options.BlendMod = EXRCopyTextureBlendModifier::Opaque;
	AddXRCopyTexturePass(GraphBuilder, RDG_EVENT_NAME("DisplayXRAtlasToSwapchain"),
		SrcRDG, OutAtlasRect, DstRDG, OutAtlasRect, Options);
	return true;
}

// The layout a frame was drawn with, for xrEndFrame: how many of its views
// carry content (the frame's mode: 1 in 2D) and where each one is. Rects
// are the view rects UE rendered (clipped as the copy clips them). Invalid
// when the frame's mode is not known yet; the compositor then uses the live
// config, as before.
static FDisplayXRFrameLayout MakeFrameLayout(bool bHaveConfig, const FDisplayXRViewConfig& VC, const TArray<FIntRect>& Rects)
{
	FDisplayXRFrameLayout L;
	if (!bHaveConfig)
	{
		return L;
	}
	const int32 N = FMath::Min3(VC.GetSubmittedViewCount(), Rects.Num(), DisplayXRMaxSubmittedViews);
	for (int32 i = 0; i < N; ++i)
	{
		if (Rects[i].IsEmpty())
		{
			break;
		}
		L.Rects[i] = Rects[i];
		L.NumViews = i + 1;
	}
	return L;
}

void FDisplayXRDevice::PostRenderViewFamily_RenderThread(FRDGBuilder& GraphBuilder, FSceneViewFamily& InViewFamily)
{
	if (!Compositor.IsValid() || !Compositor->IsReady()) return;

	// Only the viewport's own family hands off to the swapchain. Scene / reflection
	// captures also reach this extension (IsActiveThisFrame_Internal accepts a null
	// viewport), and on the per-eye UI path they would acquire an image, copy their
	// own texture into it and have that texture cleared to transparent; on the
	// other paths they released the frame's image prematurely.
	if (InViewFamily.Views.Num() > 0 && InViewFamily.Views[0]
		&& (InViewFamily.Views[0]->bIsSceneCapture || InViewFamily.Views[0]->bIsReflectionCapture || InViewFamily.Views[0]->bIsPlanarReflection))
	{
		return;
	}

	FDisplayXRCompositor* Comp = Compositor.Get();

	// The view family's render target: the swapchain image on the zero-copy
	// game path, the viewport's own RT in editor texture mode.
	FRHITexture* SrcTextureRHI = nullptr;
	if (InViewFamily.RenderTarget)
	{
		SrcTextureRHI = InViewFamily.RenderTarget->GetRenderTargetTexture();
	}

	// An image is still held from a frame whose UI composite never ran: Slate
	// skipped the window paint (minimised / occluded), or the per-eye UI path
	// stopped applying mid-flight. Release it before this frame acquires
	// another. Outside the UsesUIPerEyeTiles() gate on purpose — the path can
	// turn off (cvar aside, it reads the compositor state) while an image is
	// held, and then nothing inside the gate would ever release it.
	//
	// Released SYNCHRONOUSLY, not as an RDG pass: CopyAtlasToSwapchain below
	// acquires at graph-build time, and while the stale image is still marked
	// acquired the compositor hands back the same index. A deferred release
	// would then run at execute time after that acquire -- releasing the image
	// (and letting xrEndFrame submit it) before this frame's copy writes into
	// it, with the final release in RenderTexture_RenderThread a no-op. The
	// previous frame's graph has already executed, so its copy is queued ahead
	// of the transition + xrReleaseSwapchainImage recorded here.
	if (PendingUI_RT.IsValid())
	{
		Comp->ReleaseImage_RenderThread(GraphBuilder.RHICmdList, PendingUI_RT.Swapchain.GetReference(), PendingUI_RT.Layout);
		PendingUI_RT.Reset();
	}

	// ------------------------------------------------------------------
	// Per-eye UI (game path, r.DisplayXR.UIPerEyeTiles): UE rendered the atlas
	// into its OWN target. Copy the tiles into a swapchain image now, then clear
	// the target so the window UI Slate is about to paint lands on a transparent
	// layer; RenderTexture_RenderThread blends that layer into every tile and
	// releases the image. One tile-area copy per frame instead of zero-copy.
	// ------------------------------------------------------------------
	if (UsesUIPerEyeTiles())
	{
		if (!SrcTextureRHI) return;

		FTextureRHIRef DstRef;
		FIntRect AtlasRect;
		TArray<FIntRect> TileRects;
		int32 Idx = -1;
		if (!CopyAtlasToSwapchain(Comp, GraphBuilder, InViewFamily, SrcTextureRHI, DstRef, AtlasRect, TileRects, Idx))
		{
			return;
		}

		// Transparent black: Slate's element blend then leaves premultiplied
		// colour + coverage alpha, which the per-tile blit composites directly.
		FRDGTextureRef SrcRDG = GraphBuilder.FindExternalTexture(SrcTextureRHI);
		if (!SrcRDG)
		{
			SrcRDG = RegisterExternalTexture(GraphBuilder, SrcTextureRHI, TEXT("DisplayXRAtlasSrc"));
		}
		AddClearRenderTargetPass(GraphBuilder, SrcRDG, FLinearColor::Transparent);

		PendingUI_RT.Layout = MakeFrameLayout(RenderThreadFrameConfig->bSet, RenderThreadFrameConfig->VC, TileRects);
		PendingUI_RT.Swapchain = DstRef;
		PendingUI_RT.TileRects = MoveTemp(TileRects);
		return;
	}

	if (FDisplayXRPlatform::bRequestSharedTextureBinding)
	{
		if (!SrcTextureRHI) return;

		FTextureRHIRef DstRef;
		FIntRect AtlasRect;
		TArray<FIntRect> TileRects;
		int32 Idx = -1;
		if (!CopyAtlasToSwapchain(Comp, GraphBuilder, InViewFamily, SrcTextureRHI, DstRef, AtlasRect, TileRects, Idx))
		{
			return;
		}

		static int32 CopyCount = 0;
		++CopyCount;
		if (CopyCount == 1 || CopyCount % 300 == 0)
		{
			UE_LOG(LogDisplayXRDevice, Log,
				TEXT("[%s] Atlas copy %s (#%d): rect=(%d,%d %dx%d) src=%ux%u -> swapchain[%d] %ux%u"),
				WorldCtxTag(), CopyCount == 1 ? TEXT("ACTIVE") : TEXT("alive"), CopyCount,
				AtlasRect.Min.X, AtlasRect.Min.Y, AtlasRect.Width(), AtlasRect.Height(),
				SrcTextureRHI->GetSizeX(), SrcTextureRHI->GetSizeY(),
				Idx, DstRef->GetSizeX(), DstRef->GetSizeY());
		}

		FRHITexture* DstRHI = DstRef.GetReference();
		const FDisplayXRFrameLayout Layout = MakeFrameLayout(RenderThreadFrameConfig->bSet, RenderThreadFrameConfig->VC, TileRects);
		GraphBuilder.AddPass(
			RDG_EVENT_NAME("DisplayXR_ReleaseSwapchain"),
			ERDGPassFlags::NeverCull,
			[Comp, DstRHI, Layout](FRHICommandListImmediate& RHICmdList)
			{
				Comp->ReleaseImage_RenderThread(RHICmdList, DstRHI, Layout);
			});
		return;
	}

	// Zero-copy and IPC paths: UE drew the views where AdjustViewRect put
	// them, in SrcTextureRHI.
	TArray<FIntRect> ViewRects;
	for (const FSceneView* View : InViewFamily.Views)
	{
		if (!View || ViewRects.Num() >= DisplayXRMaxSubmittedViews)
		{
			break;
		}
		FIntRect R = View->UnscaledViewRect;
		if (SrcTextureRHI)
		{
			R.Clip(FIntRect(0, 0, SrcTextureRHI->GetSizeX(), SrcTextureRHI->GetSizeY()));
		}
		ViewRects.Add(R);
	}
	const FDisplayXRFrameLayout Layout = MakeFrameLayout(RenderThreadFrameConfig->bSet, RenderThreadFrameConfig->VC, ViewRects);

	// Atlas capture is now runtime-owned (xrCaptureAtlasDXR, driven from
	// FDisplayXRAtlasCapture::RequestCapture); no app-side RHI readback here.
	GraphBuilder.AddPass(
		RDG_EVENT_NAME("DisplayXR_ReleaseSwapchain"),
		ERDGPassFlags::NeverCull,
		[Comp, SrcTextureRHI, Layout](FRHICommandListImmediate& RHICmdList)
		{
			Comp->ReleaseImage_RenderThread(RHICmdList, SrcTextureRHI, Layout);
		});
}

// =============================================================================
// FSceneViewExtensionBase
// =============================================================================

void FDisplayXRDevice::SetupViewFamily(FSceneViewFamily& InViewFamily)
{
	if (!Session)
	{
		return;
	}

	// Scene captures (SceneCaptureUpdateDeferredCapturesInternal, inside the
	// main family's BeginRenderingViewFamily) call this again with their own
	// family, whose views already exist. The frame's view config belongs to
	// the main family, which has no views yet here: re-reading it for a
	// capture could hand the main family's xrEndFrame another frame's mode.
	if (InViewFamily.Views.Num() > 0 && InViewFamily.Views[0]
		&& (InViewFamily.Views[0]->bIsSceneCapture || InViewFamily.Views[0]->bIsReflectionCapture || InViewFamily.Views[0]->bIsPlanarReflection))
	{
		return;
	}

	// Single tunables pusher: the rig on the camera the local player renders from
	// goes to the session before this frame's locate.
	if (InViewFamily.Scene)
	{
		FDisplayXRRigManager::PushActiveRig(InViewFamily.Scene->GetWorld());
	}

	Session->Tick();

	// Tick compositor for deferred swapchain creation (needs session running)
	if (Compositor)
	{
		Compositor->Tick();
	}

	CachedViewConfig = Session->GetViewConfig();
	// The render thread records each frame's layout for xrEndFrame from the
	// mode the frame was drawn in, not the live one (FDisplayXRFrameLayout).
	ENQUEUE_RENDER_COMMAND(DisplayXRFrameViewConfig)(
		[Box = RenderThreadFrameConfig, VC = CachedViewConfig](FRHICommandListImmediate&)
		{
			Box->VC = VC;
			Box->bSet = true;
		});
	ComputeViews();
}

void FDisplayXRDevice::SetupView(FSceneViewFamily& InViewFamily, FSceneView& InView)
{
}

void FDisplayXRDevice::SetupViewPoint(APlayerController* Player, FMinimalViewInfo& InViewInfo)
{
	// The rig: see GetTrackingToWorldTransform.
	PlayerViewLocation_GameThread = InViewInfo.Location;
	PlayerViewRotation_GameThread = InViewInfo.Rotation;

	// Don't modify InViewInfo — let UE handle camera rotation naturally.
	// The per-view offset is applied in CalculateStereoViewOffset.
}

void FDisplayXRDevice::SetupViewProjectionMatrix(FSceneViewProjectionData& InOutProjectionData)
{
	// Don't override — when stereo is enabled, UE uses GetStereoProjectionMatrix
	// instead of this callback (see LocalPlayer.cpp:1269).
}

void FDisplayXRDevice::BeginRenderViewFamily(FSceneViewFamily& InViewFamily)
{
}

void FDisplayXRDevice::PreRenderView_RenderThread(FRDGBuilder& GraphBuilder, FSceneView& InView)
{
	// Game-thread CalculateStereoViewOffset + GetStereoProjectionMatrix handle
	// the per-view setup. No render-thread override needed — doing so would
	// fight UE's view matrix which already includes the mouse rotation.
}

int32 FDisplayXRDevice::GetPriority() const
{
	return INT32_MIN + 10;
}

bool FDisplayXRDevice::IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const
{
	const bool bResult = GEngine && GEngine->IsStereoscopic3D(Context.Viewport);

	// Log first call AND every transition: this is the gate that decides whether
	// any FSceneViewExtensionBase callback (SetupViewFamily etc.) fires at all.
	// In editor PIE this is expected to be false unless the SViewport opts in via
	// EnableStereoRendering(true) — which only happens for VR Preview by default.
	static bool bLoggedFirst = false;
	static bool bLastResult = false;
	if (!bLoggedFirst || bLastResult != bResult)
	{
		const FViewport* V = Context.Viewport;
		const bool bAllow = V ? V->IsStereoRenderingAllowed() : true;
		const bool bDevValid = GEngine && GEngine->StereoRenderingDevice.IsValid();
		const bool bDevEnabled = bDevValid && GEngine->StereoRenderingDevice->IsStereoEnabled();
		UE_LOG(LogDisplayXRDevice, Log,
			TEXT("[%s] IsActiveThisFrame_Internal %s -> %d (viewport=%p IsStereoRenderingAllowed=%d StereoDeviceValid=%d StereoDeviceEnabled=%d)"),
			WorldCtxTag(),
			bLoggedFirst ? TEXT("change") : TEXT("first-call"),
			bResult ? 1 : 0, V, bAllow ? 1 : 0, bDevValid ? 1 : 0, bDevEnabled ? 1 : 0);
		GLog->Flush();
		bLoggedFirst = true;
		bLastResult = bResult;
	}
	return bResult;
}

// =============================================================================
// View computation (Kooima integration)
// =============================================================================

void FDisplayXRDevice::ComputeViews()
{
	const FDisplayXRDisplayInfo DI = Session->GetDisplayInfo();
	const FDisplayXRTunables T = Session->GetTunables();
	// VIEWS, not tiles — one CachedViews entry per UE scene view, so this must
	// agree with GetDesiredNumberOfViews above (AdjustViewRect /
	// GetStereoProjectionMatrix index into this array by UE's view index).
	const int32 ViewCount = DisplayXRMaxSubmittedViews;

	// Read the located view positions from the session (render-ready, rig-
	// relative, OpenXR axes; not raw eyes — see FDisplayXRSession::GetEyePositions)
	FVector LeftEyeRaw, RightEyeRaw;
	bool bTracked = false;
	Session->GetEyePositions(LeftEyeRaw, RightEyeRaw, bTracked);

	// If no eye data yet (session not running), use nominal viewer position
	// with a standard IPD offset so we get a valid default view
	bool bUsedFallback = false;
	if (LeftEyeRaw.IsNearlyZero() && RightEyeRaw.IsNearlyZero())
	{
		bUsedFallback = true;
		const float DefaultIPD = 0.063f; // 63mm in meters
		const float NomX = (float)DI.NominalViewerPosition.X;
		const float NomY = (float)DI.NominalViewerPosition.Y;
		const float NomZ = DI.bIsValid ? (float)DI.NominalViewerPosition.Z : 0.5f;
		LeftEyeRaw = FVector(NomX - DefaultIPD * 0.5f, NomY, NomZ);
		RightEyeRaw = FVector(NomX + DefaultIPD * 0.5f, NomY, NomZ);
	}

	// Diagnostic: log eye input and fallback state
	static int32 CVCount = 0;
	CVCount++;
	if (CVCount <= 3 || CVCount % 300 == 0)
	{
		UE_LOG(LogDisplayXRDevice, Log,
			TEXT("ComputeViews #%d: tracked=%d fallback=%d L=(%f,%f,%f) R=(%f,%f,%f)"),
			CVCount, bTracked, bUsedFallback,
			LeftEyeRaw.X, LeftEyeRaw.Y, LeftEyeRaw.Z,
			RightEyeRaw.X, RightEyeRaw.Y, RightEyeRaw.Z);
		GLog->Flush();
	}

	// -----------------------------------------------------------------------
	// XR_DXR_view_rig (#396 W7, ADR-024): the runtime already applied the rig
	// during xrLocateViews, so each view arrives render-ready — pose.position is
	// the eye displacement in the rig's space and fov is the off-axis frustum.
	// There is no app-side view math left: no window-rect resolve (the runtime
	// owns the canvas), no eye factoring, no convergence-plane frustum.
	//
	// Without the extension the plugin has no view math of its own, so there is
	// nothing to fall back to — warn once and leave the cached views identity so
	// the frame renders mono rather than wrong.
	// -----------------------------------------------------------------------
	CachedViews.SetNum(ViewCount);

	// Union of the per-view fovs, for the center/mono view built at the end.
	XrFovf CenterFov = {};
	bool bCenterFovValid = false;

	if (!Session->HasViewRig())
	{
		static bool bWarnedNoViewRig = false;
		if (!bWarnedNoViewRig)
		{
			bWarnedNoViewRig = true;
			UE_LOG(LogDisplayXRDevice, Warning,
				TEXT("Runtime does not advertise %s — the plugin no longer computes the "
				     "view math itself (#396 W7). Stereo is disabled; update to a "
				     "DisplayXR runtime >= v2.0.0."),
				TEXT(XR_DXR_VIEW_RIG_EXTENSION_NAME));
			GLog->Flush();
		}
		for (int32 i = 0; i < ViewCount; i++)
		{
			CachedViews[i].Offset = FVector::ZeroVector;
			CachedViews[i].ProjectionMatrix = FMatrix::Identity;
			CachedViews[i].bValid = false;
		}
	}
	else
	{
		for (int32 i = 0; i < ViewCount; i++)
		{
			// Views beyond what the runtime located clamp to the last one, the
			// same way the Kooima path clamped to its 2-eye output.
			FVector ViewPos;
			FQuat ViewOrient;
			XrFovf ViewFov = {};
			int32 SrcIdx = i;
			while (SrcIdx > 0 && !Session->GetViewData(SrcIdx, ViewPos, ViewOrient, ViewFov))
			{
				SrcIdx--;
			}
			if (!Session->GetViewData(SrcIdx, ViewPos, ViewOrient, ViewFov))
			{
				CachedViews[i].Offset = FVector::ZeroVector;
				CachedViews[i].ProjectionMatrix = FMatrix::Identity;
				CachedViews[i].bValid = false;
				continue;
			}

			// The rig pose we submitted is the origin, so the located position
			// IS the camera-local (unrotated) eye displacement UE wants —
			// CalculateStereoViewOffset rotates it by the view rotation.
			const XrVector3f EyeLocal = {
				(float)ViewPos.X, (float)ViewPos.Y, (float)ViewPos.Z
			};
			CachedViews[i].Offset = OpenXRPositionToUE(EyeLocal);
			CachedViews[i].ProjectionMatrix = ProjectionMatrixFromFov(ViewFov);
			CachedViews[i].Fov = ViewFov;
			CachedViews[i].bValid = true;

			if (!bCenterFovValid)
			{
				CenterFov = ViewFov;
				bCenterFovValid = true;
			}
			else
			{
				CenterFov.angleLeft  = FMath::Min(CenterFov.angleLeft,  ViewFov.angleLeft);
				CenterFov.angleRight = FMath::Max(CenterFov.angleRight, ViewFov.angleRight);
				CenterFov.angleDown  = FMath::Min(CenterFov.angleDown,  ViewFov.angleDown);
				CenterFov.angleUp    = FMath::Max(CenterFov.angleUp,    ViewFov.angleUp);
			}
		}
	}

	// Diagnostic: log computed offsets
	if (CVCount <= 3 || CVCount % 300 == 0)
	{
		if (CachedViews.Num() >= 2)
		{
			UE_LOG(LogDisplayXRDevice, Log,
				TEXT("ComputeViews #%d: offset[0]=(%f,%f,%f) offset[1]=(%f,%f,%f) cameraCentric=%d"),
				CVCount,
				CachedViews[0].Offset.X, CachedViews[0].Offset.Y, CachedViews[0].Offset.Z,
				CachedViews[1].Offset.X, CachedViews[1].Offset.Y, CachedViews[1].Offset.Z,
				T.bCameraCentric);
			GLog->Flush();
		}
	}

	ComputeMonoView(bCenterFovValid, CenterFov);
}

// The monoscopic view UE requests as eSSE_MONOSCOPIC.
//
// Multi-pass stereo: only world-to-screen projections consume it (HUD, aim), so
// keep the historical definition: mean eye position, angle-wise union of the eye
// fovs.
//
// Single-pass (instanced) stereo: FSceneView::SetupViewFrustum turns it into the
// ONE culling frustum used for both eyes (frustum culling, light and reflection
// capture culling, occlusion). It must therefore contain every eye frustum. A
// union of angles about one apex does not: each eye frustum has its own apex,
// which on a display-centric rig sits metres behind the camera and on any rig
// moves every frame. Put the mono apex at the rearmost eye depth and the eyes'
// mean lateral position, then widen each side so every eye's edge ray stays
// inside from that eye's own near plane on. For the right edge of eye i with
// apex D relative to the mono apex (D.X >= 0):
//   y(z) = D.Y + (z - D.X) * tanR_i  <=  z * TanR   for all z >= D.X + near
//   =>  TanR = max_i( tanR_i + max(0, D.Y - D.X * tanR_i) / (D.X + near) )
// and symmetrically for left, up and down. Over-inclusive culling costs a few
// draws; under-inclusive culling drops content the secondary eye still needs.
// Epic's own HMD path pulls the mono apex back for the same reason
// (UnrealEngine.cpp, eSSE_MONOSCOPIC branch of CalculateStereoViewOffset).
void FDisplayXRDevice::ComputeMonoView(bool bUnionFovValid, const XrFovf& UnionFov)
{
	const int32 ViewCount = CachedViews.Num();

	FVector Mean = FVector::ZeroVector;
	double MinForward = TNumericLimits<double>::Max();
	int32 NumValid = 0;
	for (int32 i = 0; i < ViewCount; i++)
	{
		if (!CachedViews[i].bValid) continue;
		Mean += CachedViews[i].Offset;
		MinForward = FMath::Min(MinForward, CachedViews[i].Offset.X);
		NumValid++;
	}

	if (!bUnionFovValid || NumValid == 0)
	{
		CachedCenter.Offset = FVector::ZeroVector;
		CachedCenter.ProjectionMatrix = FMatrix::Identity;
		return;
	}
	Mean /= (double)NumValid;

	if (!bInstancedStereoCompiledIn)
	{
		CachedCenter.Offset = Mean;
		CachedCenter.ProjectionMatrix = ProjectionMatrixFromFov(UnionFov);
		return;
	}

	CachedCenter.Offset = FVector(MinForward, Mean.Y, Mean.Z);
	const double Near = FMath::Max<double>(GNearClippingPlane, 1.0);
	double TanL =  TNumericLimits<double>::Max();
	double TanR = -TNumericLimits<double>::Max();
	double TanU = -TNumericLimits<double>::Max();
	double TanD =  TNumericLimits<double>::Max();
	for (int32 i = 0; i < ViewCount; i++)
	{
		if (!CachedViews[i].bValid) continue;
		const FVector D = CachedViews[i].Offset - CachedCenter.Offset; // D.X >= 0 by construction
		const double Z = D.X + Near;
		const double tl = FMath::Tan((double)CachedViews[i].Fov.angleLeft);
		const double tr = FMath::Tan((double)CachedViews[i].Fov.angleRight);
		const double tu = FMath::Tan((double)CachedViews[i].Fov.angleUp);
		const double td = FMath::Tan((double)CachedViews[i].Fov.angleDown);
		TanR = FMath::Max(TanR, tr + FMath::Max(0.0, D.Y - D.X * tr) / Z);
		TanL = FMath::Min(TanL, tl + FMath::Min(0.0, D.Y - D.X * tl) / Z);
		TanU = FMath::Max(TanU, tu + FMath::Max(0.0, D.Z - D.X * tu) / Z);
		TanD = FMath::Min(TanD, td + FMath::Min(0.0, D.Z - D.X * td) / Z);
	}
	XrFovf Mono = {};
	Mono.angleLeft  = (float)FMath::Atan(TanL);
	Mono.angleRight = (float)FMath::Atan(TanR);
	Mono.angleUp    = (float)FMath::Atan(TanU);
	Mono.angleDown  = (float)FMath::Atan(TanD);
	CachedCenter.ProjectionMatrix = ProjectionMatrixFromFov(Mono);
}
