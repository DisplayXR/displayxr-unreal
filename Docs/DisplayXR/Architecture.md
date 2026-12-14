# Architecture

One-page reference for the DisplayXR Unreal plugin. Covers the class hierarchy, who owns what, and the per-frame data flow. Read this before touching session, device, or compositor code.

## TL;DR

- **One module**, `FDisplayXRCoreModule`, implements `IHeadMountedDisplayModule` and makes itself the active HMD with priority +10 above `OpenXRHMD` / `SteamVR`.
- **One session**, `FDisplayXRSession`, loads the DisplayXR OpenXR runtime *directly* (not through UE's `OpenXRHMD`) and owns the `XrInstance` / `XrSession`.
- **One custom HMD device**, `FDisplayXRDevice`, extending `FHeadMountedDisplayBase + FXRRenderTargetManager + FSceneViewExtensionBase`. UE drives it through the standard HMD interfaces.
- **One compositor thread**, `FDisplayXRCompositor`, handles the `xrWaitFrame` / `xrBeginFrame` / `xrEndFrame` handshake off UE's game and render threads. UE renders the atlas into its own window-sized target and the tiles are copied into the OpenXR swapchain so the 2D UI can be composited per eye (see [UICompositing.md](./UICompositing.md)); `r.DisplayXR.UIPerEyeTiles 0` restores the zero-copy flow (see [AtlasHandoff.md](./AtlasHandoff.md)).
- **No dual compile-time paths.** Platform differences (DLL loading, window binding, D3D12 vs Metal) live inside session and compositor code behind `#if PLATFORM_WINDOWS / PLATFORM_MAC / PLATFORM_LINUX`. There is no `DISPLAYXR_USE_UNREAL_OPENXR` or similar product-level flag — if you see it referenced somewhere, the doc is stale.

## Module map

| Module | Purpose | Load phase |
|---|---|---|
| `DisplayXRCore` | Session, device, compositor, rig components, Blueprint API, Kooima C libs | `PostConfigInit` |
| `DisplayXRInput` | Controllers / styluses from any input provider as Unreal input: `FDisplayXRInputDevice` (`IInputDevice`, `IMotionController` "DisplayXR", `IHapticDevice`), `FDisplayXRKeys`, Blueprint queries. See [ControllerInput.md](./ControllerInput.md) | `Default` |
| `DisplayXRMaterials` | Material expression nodes (`StereoIndex`, `StereoSelect`, `SideBySideCoords`, `TopBottomCoords`) | `Default` |
| `DisplayXREditor` | In-tab weaved PIE preview, component visualization proxies, rig editor UI | `PostEngineInit` (editor only) |

Only the `XRBase` UE plugin is required (`DisplayXR.uplugin`). The plugin **does not** depend on UE's `OpenXR` plugin.

## Class hierarchy

```
FDisplayXRCoreModule          (IHeadMountedDisplayModule)
  ├── Owns FDisplayXRSession  (unified OpenXR runtime wrapper)
  │     ├── XrInstance, XrSession, XrSpace handles
  │     ├── Per-frame Tick(): xrLocateViews (+ raw rig channel), stores eyes;
  │     │                     xrLocateHandJointsEXT x2 (rig chained, spec 4), stores rig-frame joints
  │     ├── Owns the left/right XrHandTrackerEXT (XR_EXT_hand_tracking)
  │     ├── Owns FDisplayXRControllers (the OpenXR action set: per instance
  │     │     bindings, per session attach + action spaces; Tick() syncs it
  │     │     after the hand locate → FDisplayXRControllerAPI snapshot)
  │     ├── Double-buffered FDisplayXRTunables + FDisplayXRViewConfig
  │     └── Owns FDisplayXRCompositor (on Windows/D3D12 path)
  │           ├── Dedicated FRunnableThread (xrWaitFrame/Begin/End loop)
  │           ├── OpenXR swapchain wrapped as TArray<FTextureRHIRef>
  │           └── Per-frame BeginFrameReady ↔ EndFrameReady events
  │
  ├── Owns FDisplayXRHandTracking  (IHandTracker modular feature, "DisplayXR":
  │                                  session joints → rig space → world, see HandTracking.md)
  │
  └── CreateTrackingSystem() → FDisplayXRDevice   (UE's view of the HMD)
         : FHeadMountedDisplayBase     — IXRTrackingSystem / IHeadMountedDisplay
         , FXRRenderTargetManager      — AllocateRenderTargetTexture, etc.
         , FSceneViewExtensionBase     — SetupView, SetupViewPoint, PreRender, ...

FDisplayXRPlatform (static)   — Routes API calls to the active session via
                                FDisplayXRCoreModule::GetSession(). Components
                                and Blueprint functions call this, never the
                                session directly.

FDisplayXRRigManager (static) — Registry of rig components. Single tunables
                                pusher: once per frame (SetupViewFamily) it
                                pushes the rig on the camera the local player
                                renders from.

UDisplayXRRigComponent (USceneComponent) — Abstract rig base; attaches under the
                                           camera it drives (else the owner's
                                           first camera). Fills BuildTunables().
UDisplayXRCamera  (UDisplayXRRigComponent) — Camera-centric rig tunables
UDisplayXRDisplay (UDisplayXRRigComponent) — Display-centric rig tunables

[Editor module]
FDisplayXRPIEPreview        — In-tab weaved PIE preview (see EditorPreview.md):
                              texture-mode session binding, invisible proxy
                              phase-anchor window, woven blit into the tab.
FDisplayXRCameraVisualizer / — FComponentVisualizers: convergence plane
FDisplayXRDisplayVisualizer    (camera rig) and display plane (display rig),
                               drawn while the component is selected.
```

## Per-frame data flow (game mode, Windows/D3D12)

```
Compositor thread (independent loop):
  1. xrWaitFrame                               (blocks on runtime vsync)
  2. xrBeginFrame
  3. Signal BeginFrameReadyEvent
  4. Wait EndFrameReadyEvent (≤ 500 ms timeout; see AtlasHandoff.md for why not 50 ms)
  5. xrEndFrame with XrCompositionLayerProjection

Game thread:
  FDisplayXRSession::Tick()
    → xrPollEvent (session state transitions)
    → xrLocateViews (predictedDisplayTime)
    → Write FDisplayXRViewConfig + eye positions to buffer[1-readIdx]
    → Atomic swap read index

  FDisplayXRDevice::UpdateViewport()
    → FDisplayXRCompositor::AcquireImage_GameThread()
        → Wait BeginFrameReadyEvent
        → xrAcquireSwapchainImage + xrWaitSwapchainImage
        → Return image index

  UE scene setup runs. FSceneViewExtensionBase callbacks on FDisplayXRDevice
  feed per-view Kooima projection into FSceneViewFamily.

Render thread:
  UE renders the scene directly into the acquired swapchain FRHITexture.
  FDisplayXRCompositor::ReleaseImage_RenderThread()
    → RHI transition → Present
    → xrReleaseSwapchainImage
    → Signal EndFrameReadyEvent     (unblocks step 4 of compositor loop)
```

The zero-copy detail — how the OpenXR swapchain image becomes an `FRHITexture` UE will render into — is in [AtlasHandoff.md](./AtlasHandoff.md).

**View count:** the session is begun on
`XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO`, so the plugin renders and submits
**exactly two views**, independent of how many tiles the runtime's active
rendering mode declares. A mode with more than two tiles is rendered as tiles 0
and 1 of that mode's grid. The tile-vs-view distinction, and what an N-view
opt-in would take, are in
[CompositorIntegration.md](./CompositorIntegration.md#views-vs-tiles).

## Session lifecycle

The session is begun and warmed to VISIBLE in `CreateSessionWithGraphics`,
before the compositor thread starts. After that the compositor thread owns the
runtime's events (`FDisplayXRSession::PumpEvents`, serialized with the frame
calls):

| Event | What the plugin does |
|---|---|
| `STOPPING` | `xrEndSession`; the frame loop parks (no frame calls, the game thread gets no image). |
| `READY` after a stop | `xrBeginSession` again; the parked loop submits empty frames until `VISIBLE`, then the frame loop resumes. |
| `EXITING` | Requests engine exit, once. |
| `LOSS_PENDING`, instance loss pending, or `XR_ERROR_SESSION_LOST` / `XR_ERROR_INSTANCE_LOST` from a frame call or `xrPollEvent` | The loop parks for good. On its next `UpdateGameWindow` the device destroys the compositor and the session, and reports stereo off from that frame on, so UE renders one normal 2D view. The editor's in-tab preview stops drawing the last woven frame. Then the device tries to bring 3D back with a new instance (see below). Under the shell, where UE's own window is hidden, the app exits instead. |

If the compositor cannot start (UE not on D3D12, session creation fails, the
session never begins), the device also reports stereo off and UE renders 2D.
Stereo only turns off in `UpdateGameWindow` (called from `UpdateViewport` on
UE 5.7, from `OnStartGameFrame` on UE 5.8), on the game thread before the
frame's draw, so it never changes in the middle of a frame. The editor
re-arms both at the next play session. A game whose 3D could not start stays
2D for the rest of the run.

After a loss, while UE renders 2D, the device tries to bring 3D back
(`FDisplayXRDevice::TickLossRecovery`, called from `UpdateGameWindow`):

1. After a wait (2 s at first), `FDisplayXRSession::BeginInstanceRecreate`
   drops the old instance and creates a new instance and system on a worker
   thread. The old instance is destroyed first, because the runtime keeps one
   live instance per process. Over IPC `xrCreateInstance` starts the service
   again and waits for it, which can take seconds, so it never runs on the
   game thread. Until the worker is done the session has no instance, and
   nothing calls into the runtime.
2. When the worker is done, the game thread adopts the new instance (action
   set, display info) and creates the compositor and the session on it, as at
   start. The runtime has picked its display again: the display if it is
   back, sim_display if not. Both count as success.
3. Stereo turns back on at the next `OnStartGameFrame`, before that frame's
   viewport draw picks its render target.

A failed try doubles the wait, up to 30 s. A new loss soon after 3D came back
keeps growing the wait rather than starting over. The editor pauses the tries
between play sessions and tries at once when the next one starts. At exit,
`FDisplayXRSession::Shutdown` waits up to 3 s for a worker still in
`xrCreateInstance`; if it is still there, the runtime is left loaded rather
than unloaded under it. `r.DisplayXR.RecoverAfterLoss 0` turns the tries off:
the game then stays 2D until it is restarted.

## Component interface (game code)

Game code and Blueprint nodes never call `FDisplayXRSession` directly. They go through `FDisplayXRPlatform` (static helpers in `DisplayXRPlatform.h`):

```cpp
FDisplayXRPlatform::SetTunables(tunables);            // IPD / parallax / near-far
FDisplayXRPlatform::SetSceneTransform(xform, bEnabled);
FDisplayXRPlatform::GetDisplayInfo();                  // physical display dimensions
FDisplayXRPlatform::GetEyePositions(L, R, bTracked);
FDisplayXRPlatform::RequestDisplayMode(bMode3D);
FDisplayXRPlatform::RequestEyeTrackingMode(bManual);
```

`FDisplayXRPlatform` routes to the active session. If no session is live (e.g. runtime not installed), calls no-op and return defaults — the game still runs in 2D.

`RequestDisplayMode` only sends the request: it asks the runtime for the rendering mode of that kind (`xrRequestDisplayRenderingModeDXR`) and the matching hardware state (`xrRequestDisplayModeDXR`), and returns `true` when they were sent. The view config is not changed there. The runtime answers later: `XrEventDataRenderingModeChangedDXR` (the session applies the new layout in `PumpEvents`) or `XrEventDataDisplayModeRequestDeniedDXR` (for example when the shell or another app owns the display). Both reach the game on the game thread through `UDisplayXREventsSubsystem` (`OnDisplayModeChanged`, `OnDisplayModeRequestDenied`). On a runtime without a mode table, `xrRequestDisplayModeDXR` is still the mode switch, so the plug-in applies the old fixed layout itself.

## The runtime owns the view math

The plugin computes **no** Kooima math. It chains an `XrDisplayRigDXR` /
`XrCameraRigDXR` descriptor onto `xrLocateViews` (the `XR_DXR_view_rig`
extension, `DisplayXR/displayxr-runtime` #396 W7 / ADR-024) and consumes the
render-ready `XrView{pose, fov}` the runtime returns — the editor preview
drives the same device path.

This is why there is no `displayxr-common` submodule and no `displayxr::math`
link here; the [displayxr-unity](https://github.com/DisplayXR/displayxr-unity)
sibling dropped the same dependency for the same reason. Re-vendoring
`display3d_view.*` / `camera3d_view.*` is blocked by the `drift-guard` workflow.

`DisplayXRStereoMath.h::ProjectionMatrixFromFov` converts the runtime's
clip-independent fov into a UE-native reverse-Z projection matrix; near/far and
the depth convention stay app-side (see
[ADR-003](./adr/ADR-003-ue-native-off-axis-projection.md) for why the plugin
builds its own matrix rather than consuming a runtime-supplied one).

Requires a runtime advertising `XR_DXR_view_rig` (DisplayXR runtime >= v2.0.0);
without it the plugin emits a one-shot WARN and renders mono, since it has no
view math of its own to fall back to.

## Platform notes

- **Windows / D3D12** is the primary development path. Session loads the runtime DLL via `LoadLibraryW` + the OpenXR `XrNegotiateLoaderRuntimeInterface`, which gives us an **in-process compositor** (not `openxr_loader.dll` + IPC). DPI awareness is set to per-monitor at module startup so the backbuffer uses physical pixels.
- **macOS** loads the runtime `.so`/`.dylib` via `dlopen` and binds via `XR_DXR_cocoa_window_binding`. Current code is stubbed on Mac for the compositor path; tracked in [TODO.md](./TODO.md) §4.
- **Android** has no session code yet (no runtime loading, no Vulkan graphics binding); tracked in [TODO.md](./TODO.md) §4.

## Common gotchas for agents

- **Don't re-introduce "dual-path" framing.** If a task requires different behavior on Mac, use `#if PLATFORM_MAC` inside session/compositor, not a product flag.
- **Don't reach into `FDisplayXRSession` from components.** Use `FDisplayXRPlatform`. The session is thread-touchpoint-sensitive (compositor thread, game, render).
- **Don't block the compositor thread.** It must stay responsive to runtime vsync. Handshake is event-based; game/render work happens elsewhere.
- **Editor PIE ≠ standalone.** UE does not call `FDisplayXRDevice::UpdateViewport()` in PIE today — that's the whole point of the in-flight [EditorPreviewNative](./EditorPreviewNative.md) work.
