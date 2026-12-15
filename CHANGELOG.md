# Changelog

All notable changes to the DisplayXR Unreal plugin are documented here.

The format is based on [Keep a Changelog](https://keepachangelog.com/), and this project adheres to [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Changed
- **Scale Depth With Convergence is on by default.** `UDisplayXRCamera::bScaleDepthWithConvergence` (#90) now defaults to on, as in the Unity plug-in, so the camera rig keeps the physical display's depth and head-motion parallax at any convergence distance. This applies to levels saved before this release that left the option at its default: a camera rig with a far convergence distance shows noticeably more depth after updating, and its nominal eye sits higher above the camera (so the view looks down at the true viewing angle). Turn the option off on the `DisplayXRCamera` component to keep the old look. Display rigs (`DisplayXRDisplay`) and rigs at infinite convergence are unaffected. Docs: `Docs/DisplayXR/DisplayRigSetup.md`.

## [0.13.2] - 2026-12-14

### Changed
- **The game's own name reaches the runtime (#113).** `xrCreateInstance` sent the fixed name `DisplayXR Unreal Plugin`, so to the runtime every Unreal game was the same app. It now sends the project name (`FApp::GetProjectName()`, cut to 127 bytes on a UTF-8 character boundary), and keeps the fixed name only when the project name is empty. The runtime uses this name to group two connections of one app (with the process tree or exe as tie-break), as a workspace tile's title when the window has none, and as an app-share source name. The name is logged at start: `DisplayXR Session: applicationName '<name>'`.

Tested with DisplayXR runtime v2.75.2 on UE 5.7.

## [0.13.1] - 2026-12-13

### Fixed
- **A packaged game opens on the 3D display, not on the primary monitor (#93).** The plug-in now reads where the panel sits on the desktop (`XrDisplayDesktopInfoDXR`, `XR_DXR_display_info` v18, with the v16 origin as a fallback) and fills `GetHMDMonitorInfo` for fullscreen and windowed-fullscreen game windows, which UE then opens on the panel at the panel's own size (windowed games get no rect there, since UE would apply it to them too). The window is also created on the panel, not shown on the primary monitor first and then moved: at module startup, before UE creates the game window, the plug-in adds the panel origin as `-WinX`/`-WinY` (the only position UE's game window creation takes) when the game gave none. A windowed-fullscreen window is checked again after Windows applies the panel's DPI scale and fitted back to the panel if that resized it, at start and after each later switch into windowed fullscreen. A windowed game is moved onto the panel once at start and centred in the panel's work area, frame included, after the DPI change. A runtime that reports the v16 origin as 0,0 (the primary monitor, or unknown) leaves the window where it is. Skipped when `-WinX`/`-WinY` is given, when the runtime did not confirm a 3D panel (for example sim_display), when the panel is the primary monitor, and in the editor. Turn it off with `r.DisplayXR.OpenOnDisplay 0`.
- **The game falls back to 2D when 3D cannot run, and a stopped session is begun again.** `IsStereoEnabled()` was always true, so when the compositor could not start (UE not on D3D12, session creation failed) UE kept rendering two views into a target nothing presented. It now reports stereo off (and no separate render target) in that case, and UE renders one normal 2D view. A lost session (`LOSS_PENDING`, instance loss pending, or `XR_ERROR_SESSION_LOST` / `XR_ERROR_INSTANCE_LOST` from a frame call or `xrPollEvent`, which is how a dead service shows up over IPC) used to keep the frame loop calling `xrWaitFrame` on it while the game thread waited 500 ms per frame for an image (about 2 fps). The loop now parks, the device destroys the compositor and the session, and the game continues in 2D (in the editor, the in-tab preview stops drawing the last 3D frame); under the shell, where UE's window is hidden, the app exits instead. After `STOPPING` (now logged with the `xrEndSession` result), a following `READY` begins the session again: the parked loop submits empty frames until `VISIBLE`, then the frame loop resumes. Docs: `Docs/DisplayXR/Architecture.md`.
- **3D comes back after a mid-run session loss (#110).** After a loss the game fell back to 2D (above) and stayed 2D until it was restarted: the instance was never re-created, so no new session could start. While the game renders 2D, the device now tries to bring 3D back: it destroys the old instance, creates a new instance and system on a worker thread (over IPC `xrCreateInstance` starts the service again and can take seconds), then creates the session and compositor on the game thread as at start, and turns stereo back on at the start of the next frame. The runtime picks its display again, so a game whose display went away continues on sim_display. The first try is 2 s after the loss; each failed try doubles the wait, up to 30 s. Under the shell the app still exits on a loss. `r.DisplayXR.RecoverAfterLoss 0` turns this off. Docs: `Docs/DisplayXR/Architecture.md`.
- **A normal package now carries the DisplayXR app manifest (#5).** Only `Scripts/PackageApp.py` wrote `<exe>.displayxr.json`, and it read `Saved/Config/DisplayXRManifest.json`, which the editor wrote only when a setting changed and which a fresh clone or build machine does not have. Editor Package Project and RunUAT BuildCookRun packaged no manifest. Now every Win64 game build writes it (`DisplayXRCore.Build.cs`) from the DisplayXR Manifest settings in `Config/DefaultEditor.ini` and stages it next to the real exe: `<Project>/Binaries/Win64/<Exe>.displayxr.json`, with the icons as `<Exe>.png` / `<Exe>_sbs.png` and the project name as `id` (lowercase letters, digits and `-`). The editor exports the icon textures to `Config/DisplayXR/Icon.png` / `Icon3D.png` (commit them; UBT cannot read textures), on change, at editor start and with *Export Icons Now*; with source control on, it checks the files out or marks them for add (or for delete when an icon is cleared), and a failed export shows a notification. A settings or icon change re-runs the step on the next build. This file alone does not get a package listed in the DisplayXR Shell, which reads sidecars only in its own folders. Listing needs a registered copy in `%LOCALAPPDATA%\DisplayXR\apps\`: run the new `Scripts/RegisterApp.py` on the packaged folder, turn on `bRegisterWithDisplayXR` (off by default) so `Scripts/PackageApp.py` does it after packaging, or have an installer write it. The copy is named after the exe (`<Exe>.displayxr.json`), so Development and Shipping builds get separate entries; it is not replaced while it points at another existing exe unless asked (`--force`). The editor no longer writes `Saved/Config/DisplayXRManifest.json`.

### Changed
- **Docs match the code (#112).** README now lists Win64 as the only supported target (the macOS compositor is a stub; there is no Android session code), the editor-preview docs describe the woven 3D view in the PIE viewport tab, Architecture.md gives the real 500 ms frame wait, the Virtual Display Height tooltip says metres, and TODO.md is brought up to date.

Tested with DisplayXR runtime v2.75.2 on UE 5.7.

## [0.13.0] - 2026-12-10

### Added
- **Camera-centric rig: depth can stay constant as the convergence distance changes (#90).** New `UDisplayXRCamera::bScaleDepthWithConvergence` (off by default, so existing levels keep their look). The camera rig's depth gain is `metersToVirtual × InvConvergenceDistance × N` (`XR_DXR_view_rig` §3, N = nominal viewing distance). The plug-in always sent `metersToVirtual = 1`, so depth and head-motion parallax faded as the convergence plane moved away: about 10× less at 10 m than at 1 m. With the option on, it sends `1 / (InvConvergenceDistance × N)`, giving the physical display's depth at any convergence distance. The nominal eye then sits `metersToVirtual ×` its height above the camera, so a far convergence looks down at the true viewing angle. Hand joints on a pre-spec-4 runtime follow the same scale. Rig-frame joints and controllers are unaffected, because the runtime maps them through the glass at finite convergence. Docs: `Docs/DisplayXR/DisplayRigSetup.md`.
- **`UDisplayXREventsSubsystem`: the runtime's answer to a 2D/3D request reaches the game (#94).** `OnDisplayModeChanged(bMode3D)` fires on any rendering-mode change; `OnDisplayModeRequestDenied(bRequested3D, Reason)` fires when the runtime refuses the game's request and says why. Both run on the game thread. Blueprint: Get Engine Subsystem (DisplayXR Events Subsystem), then bind. Each request gets one answer: a request for the mode already in use is answered at once with `OnDisplayModeChanged`, a denial is matched to the request it answers by the event's own requested mode, and a request the game has since replaced gets none.

### Fixed
- **`RequestDisplayMode` no longer changes the layout before the runtime answers, and a denied request is no longer reported as done (#94).** It used to switch the tile layout as soon as `xrRequestDisplayModeDXR` returned and log "Display mode set". That call only forwards the request and since v15 switches the display hardware alone, so `RequestDisplayMode(false)` put the plug-in in a 1x1 layout while the runtime stayed in its 3D mode, and a denied request (the shell or another app owns the display) left the game believing it had switched. It now requests the rendering mode of that kind (`xrRequestDisplayRenderingModeDXR`) and the matching hardware state, returns `true` when the request was sent, and leaves the layout to the runtime's rendering-mode-changed event. This is scenarios 1 and 2 of #73.
- **No crash at exit when `xrGetSystem` fails at start (#98).** The instance is destroyed before the runtime is unloaded, and `Shutdown` no longer calls into an unloaded runtime.
- **The camera rig follows FOV changes (#100).** `UDisplayXRCamera` read the camera's `FieldOfView` once and kept it; zoom and FOV animation now reach the 3D view.
- **Developer keys are off in Shipping builds (#99).** `I` (atlas capture) and `Shift+F1` (mouse capture) no longer work, or take the key from the game, in a Shipping build, and the `DisplayXR.CaptureAtlas` console command is not registered there. The editor and Development builds keep them.
- **The plug-in builds on UE 5.8 (#92).** UE 5.8 removed `IStereoRenderTargetManager::UpdateViewport` and the single-texture `AllocateRenderTargetTexture`, added a command list to `AllocateRenderTargetTextures`, and changed `OnBackBufferReadyToPresent` to pass a viewport provider. On 5.8 the work `UpdateViewport` did (find the game window, hook its WndProc, create the compositor once, tick it) runs from `OnStartGameFrame` for the world's game viewport, once its native window exists. The target the single-texture allocator made (B8G8R8A8, used before the compositor is ready and for per-eye UI) now comes from `AllocateRenderTargetTextures`, and the PIE preview reads the back buffer from the viewport provider. The 5.8 deprecations (`SubmitCommandsHint`, `FCoreDelegates::OnPostEngineInit`, `IsInstancedMultiViewportEnabled`, `RHICreateTexture` without a command list) are fixed too. UE 5.7 keeps its code path unchanged.
- **No more wrong-layout frame when the display switches between 2D and 3D (#103).** The compositor thread built each frame's projection layer from the live view config, and it also pumps the runtime's events, so the frame in flight at a mode change went out with the new mode's rects: 3D to 2D showed the side-by-side atlas as one flat image for a frame, and 2D to 3D woven quarters of the 2D image. The render thread now records the layout each frame was drawn in (`FDisplayXRFrameLayout`) and hands it over with the image; `xrEndFrame` and the IPC copy use it. The layer always declares two views (the `PRIMARY_STEREO` count); in a 2D frame view 1 repeats view 0, so a 2D frame still in flight after a switch to 3D shows flat instead of failing validation. Docs: `Docs/DisplayXR/CompositorIntegration.md`.
- **On-screen debug text sits flat on the screen at its normal size (#69).** UE draws the debug canvas (`AddOnScreenDebugMessage`, `stat` text, the console) through the device's stereo layers when it has any. The plug-in inherited UE's default stereo layers, which show that canvas as a face-locked quad 1 m in front of the camera and 1.2 m wide: right for a headset, but on a 3D display the text floated in front of the screen and was far too large, in 2D as well as 3D. On the per-eye UI path (the default game path, Windows D3D12) the device's stereo layers now only record the debug canvas layer, and its texture (with alpha) is composited flat into every tile on top of the window UI, with the text sized by the panel's Windows display scale. `UStereoLayerComponent` quads are not drawn on that path. The editor and the IPC array-copy path are unchanged.

Tested with DisplayXR runtime v2.75.2 on UE 5.7. The UE 5.8 build is not part of this package; build it with `Scripts\PackagePlugin.bat 5.8`.

## [0.12.1] - 2026-11-23

### Fixed
- **The plug-in follows the runtime's rendering mode instead of assuming two-view side-by-side 3D.** It now reads the display driver's active rendering mode from the runtime (view count, tile layout and view scale) and sizes its views and atlas from it, rather than assuming a 2x1 3D layout.
- **Mode changes are followed at run time.** A rendering-mode-changed event (2D to 3D and back) re-reads the active mode and updates the layout.
- **A lens-state event alone no longer changes the layout.** The layout follows the rendering mode only.

Works with DisplayXR runtime v2.70.0 and later, where each display driver serves two rendering modes: 2D and its 3D kind.

## [0.12.0] - 2026-11-16

### Added
- **Controllers and styluses from any DisplayXR input provider reach Unreal apps.** The core module now creates an OpenXR action set, suggests bindings for `/interaction_profiles/khr/simple_controller` and, when the runtime advertises `XR_LOGITECH_mx_ink_stylus_interaction` (probed before `xrCreateInstance`, enabled only then), the MX Ink stylus profile; attaches it to every session it owns, and syncs it each frame on the game thread right after the view and hand-joint locates. Grip, aim and tip poses are located in the view locate's space and used as located: the runtime places them in the frame of the rig the plug-in chained (a glass-registered stylus already in the rig frame, so a pen touching the glass renders at zero parallax over the pixel it touches). A new `DisplayXRInput` module surfaces it as Unreal keys (`DisplayXR_{Left,Right}_{Select,Menu,System,Tip_Force,Middle_Force,Front_Click,Front_DoubleTap,Back_Click,Back_DoubleTap,Docked}`, usable in Enhanced Input), `IMotionController` sources (`Left`/`Right`, `LeftGrip`/`RightGrip`, `LeftAim`/`RightAim`, `LeftTip`/`RightTip`) and haptics through `xrApplyHapticFeedback`. `DisplayXR.Controllers.RigMapping 1` (opt-in) also applies the rig's gain about its display plane, for a display-relative pen on a runtime that does not register it to the glass. Docs: `Docs/DisplayXR/ControllerInput.md`. The display path is unchanged.

### Fixed
- **The PIE preview stayed dead after a dock/float move if its restart failed.** When the PIE viewport moves to another top-level window the preview stops and restarts against the new window; if that restart failed (widget not arranged yet) nothing retried until PIE was restarted. The restart now goes through the same deferred-start ticker as the first start (retry every tick, give up and fall back to mono after 600 attempts) and is cancelled at PIE end the same way.
- **The move/resize WndProc subclass outlived the play session.** It was removed only in the device destructor, so in the editor it stayed on UE's editor window (or a destroyed PIE window) after PIE ended. It is now removed at play-session end and not re-installed until the compositor is re-armed; `WM_NCDESTROY` on the hooked window restores the original proc, so the globals never name a dead HWND.
- **The XrSession was destroyed without being ended correctly.** `Shutdown()` destroyed it without ending it, and replacing a session called `xrEndSession` from any running state, which OpenXR rejects outside `STOPPING`. Both now request exit, drain the events already queued and call `xrEndSession` only from `STOPPING`; if `STOPPING` has not arrived the session is destroyed running, as before, with a log line.
- **Atlas capture paths with non-ASCII characters were mangled.** `CaptureAtlas` converted the path prefix with `TCHAR_TO_ANSI`; `XR_DXR_atlas_capture` takes UTF-8, so it is now converted with `FTCHARToUTF8`, and a truncation to the 256-byte field drops a split multi-byte sequence instead of handing the runtime invalid UTF-8.
- **Commandlets loaded the runtime and created an XrInstance.** Cook, DDC and other commandlets, dedicated servers and `-nullrhi` runs no longer initialise the session; the module stays in the same inactive state as a machine without the runtime.
- **`DXR_UE_RELEASE_FENCE=0` still published the fence object.** The kill switch stopped signalling but still published the fence on the `RuntimeQueue`, so a runtime that probes the queue (DisplayXR/displayxr-runtime#2362) skipped its idle-wait and read the image with no ordering. With `=0` nothing is created or published now and the runtime takes its no-fence path. The default (fence on) is unchanged.
- IPC array path: the per-tile copy and the submitted `imageRect` are clamped to the array slice actually created, with a one-shot warning, so a view-config change cannot copy out of bounds (#74, #83).
- Mac/Linux: one loader-negotiate struct definition for every platform; the Mac/Linux copy declared the `XrVersion` fields as `uint32_t` (32-byte structs instead of 40) (#76, #80).
- `Scripts/PackageApp.py` runs on Python 3.12+ (no `distutils`) and reads/writes the manifests as UTF-8; the editor writes `DisplayXRManifest.json` as UTF-8 without BOM (#77, #81).
- `DisplayXRStereoMath.h` includes `RHI.h` for `AdjustProjectionMatrixForRHI`; the Win64 BuildPlugin failed with C3861 once `DisplayXRControllers.cpp` included it (#86).

### Changed
- Performance: `xrLocateViews` is resolved once and cached on the session instead of by name on every call, and the compositor thread uses a fixed-size stack array for the projection views instead of a per-frame `TArray` (#78 items 2, 3; #82).
- The `GetEyePositions` / `GetUserPosition` docs now say what they return: render-ready view positions relative to the rig origin with the rig's factors applied, in OpenXR axes (metres for the camera rig, scaled by `VirtualDisplayHeight` / canvas height for the display rig), not the raw tracked eyes. Comments only.

## [0.11.0] - 2026-11-11

The v0.10.0 tag was never published as a GitHub Release; this is the first published release with hand tracking, so it carries everything in the 0.10.0 section below as well.

### Added
- **`DisplayXR.Hands.Debug 1` draws the tracked hand joints in both views (refs #70).** One sphere per joint at its radius, both hands (left cyan, right orange, grey while a hand holds its last pose), drawn from the world's post-actor tick at `SDPG_Foreground`. App-drawn `SDPG_World` debug shapes are lost in the second view while temporal AA (TAA/TSR) is on, so a tester's own debug spheres showed in the left view only. Foreground lines skip the scene-depth test and show in both. Compiled out where debug drawing is. `Docs/DisplayXR/HandTracking.md` (validation step 4) points to it and tells app authors to draw debug shapes at Foreground. The cause of the second-view loss, in the renderer's temporal depth upscale or its history for the second view, is still open in #70.

### Fixed
- **Hands landed off-screen unless the canvas was centred on the display.** In a window or in the editor viewport, the display-plane wrist came out about `m2v x` the canvas offset away, with the opposite sign: +0.42 to +0.64 m for a PIE viewport 3.5 cm left of the display centre, and -0.42 to -0.56 m for a window 3.5 cm right of it, against -0.03 m fullscreen. The session located joints in LOCAL and rebased them with `inv(XrViewDisplayRawDXR::displayPlanePose)`. Once a view locate chains a rig, the runtime reports `displayPlanePose` as the rig pose, and it places a display-plane-relative hand source at the rig's image of the physical display centre (`-m2v * canvasCentre`): an offset in rig units under a hand in metres. The plug-in also never accounted for the canvas centre itself. The session now chains the view locate's rig on `xrLocateHandJointsEXT` (runtime `XR_DXR_view_rig` spec 4, DisplayXR/displayxr-runtime#2189, v2.47.1+), so the runtime returns the joints in the rig frame the views are in (canvas-centred, scaled like the eyes, radii too), and `FDisplayXRHandTracking` applies only axes and units. Gated on the advertised `extensionVersion >= 4`. An older runtime keeps the display-plane rebase, which is right only for a centred canvas. `Scripts/tests/pose_math_test.cpp` covers the off-centre case and the gate. The `HandJoints` log line now prints `frame=rig|plane|local`.

## [0.10.0] - 2026-11-02

### Added
- **The plug-in publishes a release fence for the runtime to wait on (#62).** At every `xrReleaseSwapchainImage` that follows UE work it signals a fence from UE's main queue through UE's own RHI (`RHISignalManualFence`, enqueued after the last write and the `Present` transition). It publishes the fence (`D3D12_FENCE_FLAG_SHARED`, same-adapter) and the value as D3D12 private data on the queue handed to `xrCreateSession`. **Publish only:** the plug-in does not wait on it. The runtime is the enforcing side (DisplayXR/displayxr-runtime#2362: the hub's ingest context GPU-waits the published fence), so this costs no frame time until a runtime consumes it; DisplayXR runtime main does so on its hub route (DisplayXR/displayxr-runtime#2364). Experimental; the contract is in `Docs/DisplayXR/AtlasHandoff.md`, *Release fence*. `DXR_UE_RELEASE_FENCE=0` stops publishing (diagnostic).
- **Hand tracking (Ultraleap / Leap Motion and any other source the runtime serves) through standard OpenXR `XR_EXT_hand_tracking`, exposed as Unreal's `IHandTracker` modular feature (device type `"DisplayXR"`).** The session probes and enables the extension, reads `XrSystemHandTrackingPropertiesEXT.supportsHandTracking`, creates left/right `XrHandTrackerEXT` for every session it owns and locates all 26 joints per hand each frame on the game thread, right after `xrLocateViews` at the same predicted display time. `FDisplayXRDevice::GetHandTrackingState` now fills `FXRHandTrackingState`, so Blueprint's **Get Hand Tracking State** and the XRVisualization nodes work without any plugin-specific node. Joints are rebased onto the physical display plane with the raw rig channel (`XrViewDisplayRawDXR`, now chained on the view locate) exactly as the runtime's `cube_handle_d3d11_win --hands` reference does, then follow the same rig mapping as the eyes (display rig: `virtualDisplayHeight / canvasHeight`; camera rig: `-nominalZ`) and the camera the local player renders from (`GetTrackingToWorldTransform`, new) — so camera motion carries the hands and eye-tracked parallax never does. Docs: `Docs/DisplayXR/HandTracking.md`. Motion-controller input (hand bones as `IMotionController` sources, pinch actions, Ultraleap Tier 1, gamepad) is a tracked follow-up, not in this change.
- `Scripts/tests/pose_math_test.cpp` + a `pose-math-test` lint job: the OpenXR <-> UE pose conversion and the `XrPosef` helpers now live in a UE-free header (`Source/DisplayXRCore/Private/Native/dxr_pose_math.h`) and are checked with a bare compiler on every PR.

### Fixed
- **Washed-out colour on runtime v2.21.1 and newer.** The plug-in created the atlas swapchain as `B8G8R8A8_UNORM` (in-process) or `R8G8B8A8_UNORM` (IPC array path) and UE wrote encoded bytes into it. The runtime's format-honest colour contract (runtime ADR-044) reads a UNORM swapchain as linear and encodes it again, so the image was encoded twice. The plug-in now requests the `_SRGB` sibling (91 / 29) with `XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT` and keeps rendering through UNORM views of the runtime's TYPELESS in-process image (runtime #1503, v2.17.0+), so the encoded bytes are declared as encoded. On the IPC path the service's image is typed `_SRGB`, so the copy-destination array is wrapped `_SRGB`. Same arrangement as UE's own `OpenXRHMD`. A runtime that does not offer the `_SRGB` format falls back to UNORM with a warning.
- **`RuntimeQueue creation failed (0x80070057)` on an Intel UHD adapter was UE running D3D11, not a queue the driver rejects (refs #63).** This is a clean refusal, not support: an SM5-only adapter still needs the project to cook `PCD3D_SM5` for D3D12 (see README, *Requirements*). When the adapter cannot run any D3D12 shader format the project cooked (an SM5-only iGPU against a project that cooks only `PCD3D_SM6` for D3D12), UE falls back to the D3D11 RHI and `RHIGetNativeDevice()` returns an `ID3D11Device*`. The compositor cast it to `ID3D12Device` and called `CreateCommandQueue`, which lands on vtable slot 8 of the D3D11 interface (`CreateUnorderedAccessView`) and returns `E_INVALIDARG`. The compositor and the editor's woven-surface cache now check `IsRHID3D12()` first and refuse with one warning naming the RHI and the fix (cook `PCD3D_SM5` for D3D12 too, `+D3D12TargetedShaderFormats=PCD3D_SM5`), instead of calling into an interface the device does not have. With `PCD3D_SM5` cooked for D3D12, UE stays on D3D12 on such an adapter and the session comes up.
- `FDisplayXRCompositor::Shutdown` flushes the render/RHI threads before it stops the compositor thread, so no enqueued release-fence signal is left unsubmitted under a runtime waiting on it.
- `OpenXROrientationToUE` / `UEOrientationToOpenXR` (`DisplayXRStereoMath.h`) mapped quaternions as `(-z, x, y, +w)`, the conjugate of the correct `(-z, x, y, -w)` (Epic's `ToFQuat`): the basis change is a reflection, so the old mapping rotated the wrong way round. Nothing consumed either helper before this release (views only use positions), so no shipped behaviour changes; hand-joint orientations are the first consumer.

## [0.9.4] - 2026-09-19

### Fixed
- **The plugin submitted the active rendering mode's tile count as the OpenXR view count, which a conformant runtime now rejects.** `GetDesiredNumberOfViews()` returned `max(TileColumns * TileRows, 2)` and the compositor's `XrCompositionLayerProjection::viewCount` followed it, so the render loop was N-wide even though the plugin's *content* has only ever been two views. DisplayXR runtime `main` makes `XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO` — the type this plugin begins its session with — report exactly 2 views and makes `xrEndFrame` refuse a projection layer with `viewCount > 2` under it (`XR_ERROR_VALIDATION_FAILURE`). On a display whose active mode has more than two tiles the plugin would therefore have had every frame rejected. The submitted view count is now clamped to 2 (`DisplayXRMaxSubmittedViews`), while the **tile geometry** still comes from the mode, so `AdjustViewRect` paints tiles 0 and 1 of that mode's grid and the runtime's under-submit contract composites the frame. Nothing changes on any display that ships — every one of them reports a 1x1 (2D) or 2x1 (3D) mode, where the two counts are equal. See [the runtime's view-configuration model](https://github.com/DisplayXR/displayxr-runtime/blob/main/docs/reference/view-configuration-model.md).
- **The IPC array-copy path could write past the end of the swapchain array.** The same tile count drove `CopyInfo.DestSliceIndex` in `ReleaseImage_RT` while the array swapchain is created with `arraySize = 2`, so a 4-tile mode would have issued copies to slices 2 and 3 of a two-slice texture. The copy loop and the swapchain's `arraySize` now share one constant.
- The instanced-stereo layout warning fired on layouts ISR can in fact render. With exactly two views submitted, any mode with **two or more columns** puts both of them side by side at `Y = 0` — what ISR draws. The warning is now scoped to the one layout that still breaks it: a single-column, multi-row (top/bottom) mode.
- Release tooling: the packaged binaries' Authenticode check is now **fail-closed** and prefers PowerShell 7 (`pwsh`). Windows PowerShell 5.1 launched from git-bash on a box that also has pwsh inherits pwsh's `PSModulePath`, cannot load `Microsoft.PowerShell.Security`, and the old "count the non-Valid DLLs" test read that errored pipeline as zero failures — reporting `SIGNED=yes` for the v0.9.3 run on an unproven package. The check now counts *successes* against the total and reports `unverified` unless every DLL comes back Valid.

### Changed
- **`FDisplayXRViewConfig` splits its two counts.** `GetViewCount()` is replaced by `GetTileCount()` (atlas grid geometry: atlas sizing, view-rect placement, copy offsets) and `GetSubmittedViewCount()` (the OpenXR view count: projection views, `CachedViews`, array slices, clamped to `DisplayXRMaxSubmittedViews`). Conflating the two is what the fixes above were. Private plugin header; no public API change.
- **Runtime ABI pin bumped to `displayxr-runtime@c1e4fe00d`.** Re-vendored `XR_DXR_display_info.h` (spec v16 → v19) and `XR_DXR_view_rig.h` (comment only). The `display_info` diff is purely additive: the `XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR` enum value, `XrDisplayDesktopInfoDXR` (v18) and `XrEventDataDisplayModeRequestDeniedDXR` (v17). No existing struct changed size or layout, and the plugin uses none of the new members yet. **This release requires DisplayXR runtime v2.17.0 or newer.**

Verified on the Windows box against runtime v2.17.1: exactly 2 views located and submitted in every mode, a Quad (2x2) mode accepted both in-process and on the IPC path, and zero `XR_ERROR_VALIDATION_FAILURE` (DisplayXR/displayxr-unreal#59).

## [0.9.3] - 2026-09-17

### Changed
- Removed the dead off-axis projection math and the docs that still named it (the runtime owns the view math via `XR_DXR_view_rig`); `Docs/DisplayXR/InstancedStereo.md` gains *Culling under ISR*, *The Nanite single-pass velocity bug* and a list of other secondary-eye engine issues found in 5.7.4.

### Fixed
- **Moving Nanite meshes shimmered in the secondary eye under instanced stereo.** Not a plugin defect: with `r.Nanite.MultipleSceneViewsInOnePass=1` (UE's default) Nanite draws both scene views in one pass, so `Nanite::EmitDepthTargets` runs the depth/velocity export once over the whole family rect (`DumpGPU` shows the pass `Emit Scene Depth/Resolve/Velocity` with `ViewRect = (0, 0, 3840, 1080)`, scope `View0 (together with 1 more)`). `CalculateNaniteVelocity` reconstructs each pixel with the Common.ush helpers `SvPositionToWorld()` / `SvPositionToScreenPosition()`, which read the **primary** view's uniform buffer, so secondary-eye pixels are converted in the primary eye's viewport and get garbage motion vectors — the right half of `SceneVelocity` comes out several times larger than the left and worsens towards the right edge, while the ordinary `VelocityParallel` pass in the same frame stays symmetric. Every temporal consumer (TSR, Lumen reflections, SSR, motion blur) then shimmers on moving Nanite meshes in the right eye, while static geometry (no `PRIMITIVE_SCENE_DATA_FLAG_OUTPUT_VELOCITY`) is clean. `FDisplayXRDevice` now also forces `r.Nanite.MultipleSceneViewsInOnePass=0` when it detects instanced stereo, under the existing `r.DisplayXR.InstancedStereoWorkarounds` opt-out; instanced stereo stays enabled and only Nanite gives up its single-pass saving. The cvar is gated on `View.bIsMultiViewportEnabled`, so this changes nothing for non-stereo rendering or projects without Nanite. See `Docs/DisplayXR/InstancedStereo.md`.
- **Instanced stereo culled both eyes with a frustum that did not contain them.** Under single-pass stereo the engine builds one culling frustum for the pair from the device's `eSSE_MONOSCOPIC` answers. `CalculateStereoViewOffset` ignored that index and `GetStereoProjectionMatrix` returned an angle-wise union of the eye fovs, so the culling apex stayed at the camera while the eye frusta have their own apexes (metres behind the camera on a display-centric rig, moving every frame on any rig); edge content, lights and reflection captures could be culled for the pair while the secondary eye still needed them. When instanced stereo is compiled in, the mono view now sits at the rearmost eye depth and the eyes' mean lateral position and is widened so every eye's edge ray stays inside from its own near plane (`ComputeMonoView`). Multi-pass stereo is unchanged. On the test project's display-centric rig this was the difference between a broken ISR image (checker materials, black shadow slab, no lighting) and a correct one. Docs: `Docs/DisplayXR/InstancedStereo.md` gains *Culling under ISR* and a list of secondary-eye engine issues found in 5.7.4 (Lumen front-layer translucency uniform buffer, `ViewRectMinAndSize`).

## [0.9.2] - 2026-09-13

### Changed
- Docs: new `Docs/DisplayXR/InstancedStereo.md` (enabling `vr.InstancedStereo` in 5.7, what the plugin supports, the sky-light capture engine bug and evidence, and the separate Slate background-blur PSO crash under ISR on D3D12 with its cvar workarounds); linked from both READMEs; TODO ADR-005 parity item answered.

### Fixed
- **Instanced stereo (`vr.InstancedStereo`) crashed the game within seconds.** Not a plugin defect: UE 5.7's real-time sky-light reflection capture takes a bitwise snapshot of the view (`ViewSnapshotCache::Create`, which nulls only the uniform-buffer refs), sets it to a full-view pass and calls `UpdateProjectionMatrix`, whose `SetupViewFrustum` assigns `StereoCullingFrustum = nullptr` on the snapshot — releasing a `TSharedPtr` the snapshot never owned. The real owners then double-release the instanced-stereo culling frustum and the process dies on whichever release lands on reused memory (`FSceneView::~FSceneView`, the async scene-renderer cleanup, or a corrupted pointer in the renderer). Reproduced 9/9 with this plugin on both atlas paths and with UE's own `OpenXRHMD` against the same runtime; in Shipping it presents as a black window with no frames reaching the runtime. `FDisplayXRDevice` now detects instanced stereo at creation (`FStereoShaderAspects`) and forces `r.SkyLight.RealTimeReflectionCapture=0` with a warning, which ran a five-minute on-panel test at ~48 fps with zero crashes; sky lights fall back to their captured cubemap. `r.DisplayXR.InstancedStereoWorkarounds 0` opts out. It also warns when the runtime reports a tile layout ISR cannot render (more than two views or more than one row). See `Docs/DisplayXR/InstancedStereo.md`.

## [0.9.1] - 2026-09-10

### Fixed
- **The plugin reported itself as a head-tracked camera, so games handed it camera placement.** `FHeadMountedDisplayBase::IsHeadTrackingAllowed()` answers `IsStereoEnabled() || IsHeadTrackingEnforced()`, and our `IsStereoEnabled()` is unconditionally true, so UE was told "head-tracked" whenever the plugin was loaded. `UCameraComponent::IsXRHeadTrackedCamera()` gates on that, and a camera component that takes the branch drops its own view calculation — Lyra's discards its entire camera-mode-stack result, which left the player view stuck at the world origin (character not visible) and stopped control rotation from reaching the view (mouse look dead). `FDisplayXRDevice` now overrides `IXRTrackingSystem::IsHeadTrackingAllowed` to return `IsHeadTrackingEnforced()` — the same statement as `GetCurrentPose` returning false: stereo yes, head-mounted no. Stereo is unaffected: `ULocalPlayer::CalcSceneView` applies the per-eye offsets off `IsStereoscopic3D()`, not head tracking. Side effects are the flat-display defaults coming back — `LimitViewPitch` clamps pitch again, camera-shake pitch limits apply, `bLockToHmd` is ignored, and `IsHeadMountedDisplayEnabled()` returns false so game-side VR branches treat us as a flat display. `vr.HeadTracking.bEnforced 1` restores the head-tracked paths.

## [0.9.0] - 2026-09-10

### Fixed
- **2D UI (UMG/Slate) was painted once across the eye atlas.** On the game path Slate's stereo-composite step paints the whole window's UI into the viewport render target — the swapchain image holding both eye tiles — so the left eye showed the left part of the HUD and the right eye the right part, each scaled up by the weave; the UI was also painted after the image had been released. UE now renders the atlas into its own window-sized target, `PostRenderViewFamily` copies the tiles into the swapchain image and clears the target, Slate paints the UI onto that transparent layer, and `RenderTexture_RenderThread` alpha-blends it into every eye tile (screen plane) before releasing the image. Costs one tile-area copy per frame; `r.DisplayXR.UIPerEyeTiles 0` restores the zero-copy flow. Hit-testing is unchanged (window pixels in, window pixels out). The target is sized from the viewport (not the compositor's bound overlay, whose size the runtime derives from what we render — a feedback loop). See `Docs/DisplayXR/UICompositing.md`.
- **Scene / reflection captures no longer touch the swapchain hand-off.** Their view families reach the device's view extension too and used to release the frame's swapchain image prematurely (and, on the per-eye UI path, would have copied the capture into the swapchain and cleared the capture's target). `PostRenderViewFamily_RenderThread` now ignores them.

### Changed
- **The game path is no longer zero-copy by default.** UE renders the stereo atlas into its own window-sized render target and the tiles are copied into the OpenXR swapchain image once per frame so the window's 2D UI can be composited into every eye tile (`r.DisplayXR.UIPerEyeTiles`, default 1, `ECVF_ReadOnly`: set it in `DefaultEngine.ini` or with `-dpcvars`). `r.DisplayXR.UIPerEyeTiles 0` restores the v0.8.0 zero-copy flow. Editor texture mode and the IPC array-copy path are unchanged. See `Docs/DisplayXR/UICompositing.md`.

## [0.8.0] - 2026-09-09

### Added
- **Rig gizmos in the editor.** Selecting a `DisplayXR Camera` draws its convergence plane — the screen plane at `1/InvConvergenceDistance` in front of the camera, sized from the camera's FOV and aspect, with edges back to the camera; inverse distance 0 (parallel) shows a 2 m preview plane in a different hue. Selecting a `DisplayXR Display` draws the display plane at the camera transform, sized from `VirtualDisplayHeight` or the physical display the runtime reports. Implemented as `FComponentVisualizer`s registered by `DisplayXREditor`; no runtime-module change. Tuning convergence no longer needs a Play-and-look cycle. ([#47](https://github.com/DisplayXR/displayxr-unreal/issues/47))

### Fixed
- **Camera-centric rig sent the camera's horizontal FOV as `verticalFov`.** `UDisplayXRCamera` forwarded `UCameraComponent::FieldOfView` — which Unreal defines as the *horizontal* angle — straight into the rig's vertical field, so the stereo frustum did not match the 2D view (90° tall instead of 58.7° for the default camera). (The Unity sibling is correct as-is: its `Camera.fieldOfView` is vertical.) The rig now derives the vertical angle the way UE itself does — `FMinimalViewInfo::CalculateProjectionMatrixGivenViewRectangle` with the local player's aspect-ratio axis constraint and the stereo canvas rect (published from `AdjustViewRect`), reading the vertical half-angle off the projection matrix — so `MaintainYFOV` / `MaintainXFOV` / `MajorAxisFOV` and constrained-aspect cameras all match their 2D framing. `FDisplayXRTunables::FovOverride` now carries the vertical angle; an orthographic camera sends 0 and gets the runtime's default vertical fov. ([#43](https://github.com/DisplayXR/displayxr-unreal/issues/43))
- **Per-camera rigs.** `UDisplayXRCamera` / `UDisplayXRDisplay` are now scene components (via the new `UDisplayXRRigComponent` base) so a rig attaches under the camera it drives; unattached rigs still bind to the owner's first camera as before. `FDisplayXRRigManager` is the single tunables pusher: once per frame (`SetupViewFamily`, before the locate) it sends the tunables of the one rig on the camera the local player renders from — the view target's first active camera component, `AActor::CalcCamera`'s rule. Previously every rig pushed every tick into the single session slot, so with several cameras on one pawn the last rig to tick won, non-deterministically. A rendered camera with no rig now resets the session to default tunables instead of inheriting the previous rig's (the session outlives PIE). ([#45](https://github.com/DisplayXR/displayxr-unreal/issues/45))
- **Docs: the display plane is the camera transform.** The `UDisplayXRDisplay` header and README described a display placed independently of the camera ("parent transform defines the display; camera is a child"); that was a mis-port. In both plugins the camera transform is the display plane and the viewer moves around it.

### Removed
- `DisplayXRComponentProxies` (`UDisplayXRCameraProxy` / `UDisplayXRDisplayProxy`): dead code — nothing instantiated them and they drew a fixed 100 cm frustum unrelated to any tunable.

### Changed
- **`UDisplayXRCamera` / `UDisplayXRDisplay` base class changed from `UActorComponent` to `USceneComponent`** (via `UDisplayXRRigComponent`). Existing Blueprints load without warnings; the rig node is re-nested under the scene root and can be dragged under the camera it drives. Cooked content needs a re-cook, as for any plugin binary change.

## [0.7.0] - 2026-08-15

### Added
- **Weave-to-texture preview inside the PIE viewport tab** ([#38](https://github.com/DisplayXR/displayxr-unreal/issues/38) M2, Unity-parity, verified weaved 3D on hardware). With `r.DisplayXR.EditorNativePIE 1`, Play shows the runtime's **woven** output in the PIE tab itself — no separate window. The pipeline: UE renders the SBS atlas into the viewport's **own** render target (in editor texture mode the plugin refuses every separate-RT hook — a docked stereo viewport with a separate RT flips Slate's window present onto its stereo-composite path, which renders the whole editor UI into the XR target); `PostRenderViewFamily_RenderThread` copies the atlas into the OpenXR swapchain each frame; the session is bound in texture mode (`sharedTextureHandle` = a worst-case-sized shared D3D12 surface per runtime ADR-010, plus an invisible click-through proxy child window over the viewport as the display processor's interlace-phase anchor); one full-window `XrDisplayZoneDXR` on `xrLocateViews` + the projection layer supplies the weave canvas; and `OnBackBufferReadyToPresent` blits the woven texture 1:1 into the tab via XRBase's format-safe `AddXRCopyTexturePass`. The PIE viewport is also unset from the window's registered-viewport slot for the duration (`RegisterGameViewport` installs it at Play; a registered stereo viewport re-triggers the composite path regardless of the RT refusals). Proxy dims are forced even so the tile halving is exact across UE's view rects, the copy, and the runtime's imageRects. The rect is captured once at PIE start (live move/resize glue is M3). `r.DisplayXR.EditorNativePIEMirror 1` forces the legacy top-level mirror window, which is also the automatic fallback when the runtime lacks `XR_DXR_display_zones`.

- **Live viewport tracking for the in-tab preview** (#38 M3). The preview follows the PIE viewport every editor tick: layout moves (splitters, panel changes) apply immediately — interlace phase is computed from the proxy's live screen rect — while size changes settle through a 0.35 s debounce before the zone, proxy, and blit update together (per-frame canvas resize causes runtime swapchain-realloc storms; whole-window drags are free since the proxy is a child window the display processor tracks on its own). Moving the viewport into a different top-level window (dock↔float) restarts the preview against the new window — a deliberate teardown/rebind rather than `SetParent`, which is the known weaver stereo-collapse trap. Verified live: mid-Play editor resizes settle to even canvases and back with no device hang.

- **The in-tab preview is now the default and only editor preview** — `r.DisplayXR.EditorNativePIE` defaults to `1` (set `0` for no editor preview at all). On a runtime without `XR_DXR_display_zones` the module warns once at Play and the editor stays 2D.

### Removed
- **`FDisplayXRPreviewSession` and the SceneCapture editor preview** (2000+ lines): the standalone second OpenXR session, its raw-Win32 window, and the `USceneCapture2D` render path. The in-tab preview drives the same `FDisplayXRDevice` path a packaged game uses.
- **The raw-Win32 mirror window and `r.DisplayXR.EditorNativePIEMirror`.** The mirror rode the separate-render-target path, which the Slate stereo-composite trap makes unusable in a docked editor; texture mode made it redundant rather than fixable.
- The never-read `FDisplayXRPlatform::bSuppressCompositor`, and the Phase-1 instrumentation logging in `DisplayXRDevice.cpp` (per-call counters, first-call one-shots, `GLog->Flush` spam).

### Fixed
- **Editor play sessions now rebind the OpenXR session each cycle.** The XrSession outlives PIE, so a second Play left it bound to the previous cycle's destroyed window (and never saw the new shared-texture handle — the binding rides `xrCreateSession`). The compositor now recreates the session whenever the editor supplies the bound window; the game path keeps create-once. Also closed the fresh-process race where the first PIE draw could bind a compositor to UE's own window before the proxy existed.
- **An optional extension can no longer take the whole session down.** If `xrCreateInstance` rejects the enabled-extension list, the plugin retries once with only the core set (display info, atlas capture, the graphics/window bindings) and logs loudly. A runtime may advertise an extension and still refuse to enable it — most often an undeclared dependency, which surfaces as `XR_ERROR_VALIDATION_FAILURE` against the list as a whole and names no culprit. Degrading to mono is survivable; creating no instance at all means no HMD device and DisplayXR silently absent.
- **`XR_DXR_display_zones` is vendored, probed, and enabled.** A zone chained on `xrLocateViews` scopes the view-rig framing to a window-pixel rect (the rect *is* the canvas) and the same zone on the projection layer binds it at `xrEndFrame`. This is the canvas source the runtime's weave-to-texture path needs for the in-viewport editor preview ([#38](https://github.com/DisplayXR/displayxr-unreal/issues/38)); nothing submits zones yet, so behavior is unchanged. Availability is exposed as `FDisplayXRSession::HasDisplayZones()` and logged AVAILABLE/ABSENT at instance creation. It is enabled together with its dependencies — `XR_DXR_local_3d_zone` (whose `XrLocal3DZoneMaskDXR` it reuses) and `XR_DXR_view_rig` — or not at all, since OpenXR rejects the entire list when a dependency is missing.

### Fixed
- **Second and later PIE sessions never rebuilt the compositor.** `bCompositorCreationAttempted` was a function-local `static` in `FDisplayXRDevice::UpdateViewport`, so it latched for the whole editor process: pressing Play a second time left the native-PIE path with no compositor and stereo silently off. It is now a device member with an explicit lifecycle — `NotifyPlaySessionEnded()` drops the compositor while the window its session is bound to is still alive (and leaves creation disarmed so teardown can't rebuild against a dying window), and `NotifyPlaySessionStarting()` re-arms it on the next Play. Game/standalone behavior is unchanged: neither hook is called outside the editor.

### Changed
- **ABI pin bumped to `displayxr-runtime@b0e5889` (runtime#803, display-zones spec v3)** to adopt `XR_DXR_display_zones`. The five previously vendored headers changed in comments and `SPEC_VERSION` values only — no struct or ABI change. `SPEC_VERSION` numbers jump (`view_rig` 1→3, `win32_window_binding` 1→8, `display_info` 1→16, `atlas_capture` 1→3, `cocoa` 1→6) because runtime#738 restored the pre-rename `XR_EXT_*` numbering; this is exactly why capability gates test the extension **name** and never the version. `XR_DXR_local_3d_zone.h` is now vendored too — `XR_DXR_display_zones.h` includes it — and both are covered by the `abi-guard` job.
- **The runtime now owns the view math — the plugin computes no Kooima.** Both the runtime device path and the editor preview chain an `XrDisplayRigDXR` / `XrCameraRigDXR` descriptor onto `xrLocateViews` (`XR_DXR_view_rig`) and consume render-ready `XrView{pose, fov}`; the fov is clip-independent, so near/far and UE's reverse-Z convention stay app-side via the new `ProjectionMatrixFromFov`. The runtime also owns the canvas geometry, so the per-frame window-rect resolve is gone. Brings Unreal to parity with [displayxr-unity](https://github.com/DisplayXR/displayxr-unity), which made the same move in `9a2ba6b`. (`DisplayXR/displayxr-runtime` #396 W7, ADR-024; [#36](https://github.com/DisplayXR/displayxr-unreal/issues/36))

### Removed
- **The `displayxr-common` git submodule and the whole `displayxr::math` integration.** Gone with it: the six `*_impl.c` compile shims, both `PrivateIncludePaths` entries, `CStandard = CStandardVersion.C17`, and the scoped C4456 suppression — all of which existed only to compile the vendored library. `.gitmodules` is deleted; `git submodule update --init` is no longer part of setup. Do not re-vendor the math: the `drift-guard` workflow fails on it.

### Notes
- The rig descriptor is submitted with an **identity pose**. `XrView.pose` comes back in the locate space (rig pose + eye displacement) and the rig orientation is baked into the returned fov, while UE applies camera placement and rotation itself in `CalculateStereoViewOffset` — forwarding the camera transform double-counts both. Consequently `SetSceneTransform` no longer feeds the view math and is now diagnostic only.

### Requirements
- Requires a DisplayXR runtime advertising `XR_DXR_view_rig` (>= v2.0.0, already the v0.6.0 minimum — no new requirement). The capability gate tests the extension **name**: released v2.0.0 reports `SPEC_VERSION 1` (numbering restarted at the `XR_EXT_*`→`XR_DXR_*` rename) while carrying the full spec-3 structs, so a version-based gate would wrongly reject it. Without the extension the plugin warns once and renders mono rather than wrong.

## [0.6.0] - 2026-08-01

### Changed
- **BREAKING — DisplayXR OpenXR extensions renamed `XR_EXT_*` → `XR_DXR_*`.** The vendor-specific extensions were sitting in the `EXT` (cross-vendor Khronos) namespace they were never entitled to; they now use the DisplayXR `DXR` tag. Covers `atlas_capture`, `display_info`, `win32_window_binding`, and `cocoa_window_binding` — headers, enum/struct/function names, and extension-name strings. **Requires DisplayXR runtime >= v2.0.0**; older runtimes do not advertise the renamed extensions. (DisplayXR/displayxr-runtime#734)
- Pinned the `displayxr-common` submodule to the released `v2.0.0` ref (was a temporary pre-release SHA).

### Added
- Portable code-signing for the packaged `Binaries/Win64` DLLs via a provider-runner `sign-artifact` workflow (`DXR_SIGN_REPO`), replacing the local-cert-only path. Signing stays capability-gated — an unset env yields an unsigned ZIP rather than a failed build. (#29, #30, #31)

### Fixed
- **Plugin did not compile against the renamed headers.** The rename swept `PFN_xrSetSharedTextureOutputRectEXT` → `...DXR`, but ADR-031 removed that entry point from the runtime API entirely (display zones are the sole region paradigm). The dead, null-guarded output-rect path is gone from the compositor and the editor preview session — behavior-neutral against runtime v2.0.0, which never resolved the pointer.
- **`displayxr-common` v2.0.0 integration.** The OpenXR-typed wrappers are now pure pointer-casts over a new `dxr_view_math.c` core, which no module compiled; both `DisplayXRCore` and `DisplayXREditor` gained a `dxr_view_math_impl.c` shim. The wrappers' C11 `_Static_assert` layout guards also need `CStandard = CStandardVersion.C17` — MSVC's default C mode rejects them.

## [0.5.1] - 2026-07-03

### Changed
- Removed the blanket Ctrl swallow so Ctrl now reaches UE. The runtime + shell arbitrate the Ctrl-prefixed chords (Ctrl+L / Ctrl+1/2/3 / Ctrl+Space), so the plugin no longer swallows Ctrl. Requires DisplayXR runtime v1.27.0+ for the chord arbitration. (#667)
- Relicensed to Apache-2.0; vendored OpenXR extension headers remain BSL-1.0.

### Added
- Packaged `Binaries/Win64/*.dll` are now EV code-signed before zipping. (#666)

## [0.5.0] - 2026-06-29

UE is now a first-class DisplayXR shell citizen — it renders correctly over IPC and behaves correctly under the workspace shell.

### Added
- **Render over IPC (shell / forced-IPC).** The single-tiled `arraySize=1` shared-texture swapchain is non-coherent cross-process from UE's process (proven: even a dedicated device's writes don't reach the D3D11 service). Over IPC, UE now renders both eyes side-by-side into a private RT and `CopyTexture`s each eye into a slice of a canonical `arraySize=2` RGBA swapchain (robust on an engine device). In-process keeps the single-tiled zero-copy path. Resolves the 0.4.3 "content arrives black at the service compositor" known issue. (#23)
- **Camera-look under the shell.** UE routes mouse by capture/cursor-position, not focus, so under the shell (cursor over the shell window, UE never foreground) injected input is dropped. The plugin now feeds the forwarded drag delta straight to the local `PlayerController` (`AddYaw/PitchInput`, the same path the game's own look mapping uses), driving look regardless of focus/capture.
- **Keyboard input under the shell.** Forwarded `WM_KEY*`/`WM_MOUSE*` are relayed from the bound overlay to UE's real window (WASD/QE). Ctrl is intentionally swallowed — the shell reserves it for its chords (Ctrl+L / Ctrl+1/2/3 / Ctrl+Space) and UE's default pawn binds LeftControl to vertical movement.

### Fixed
- **Teardown hang.** Closing the app under the shell hung forever — the runtime drives `EXIT_REQUEST → STOPPING`; `xrEndSession` then queues `EXITING`, but the compositor loop parked on STOPPING before polling again, so EXITING was never received and the app spun a parked session-less loop. The loop now pumps events every iteration (before the park gate), requests engine exit on `EXITING`, and wakes/bails the game thread on park. Closes instantly.
- **Stray fullscreen window over the shell.** UE's own top-level window showed its mono mirror on the desktop. It is now clipped to an empty region (full-size at its origin so the overlay geometry + Kooima and the swapchain present are untouched), and — because UE's blocking startup load stalls the game thread — a small watcher thread (independent of the game thread) hides it the instant it appears, so it no longer covers the shell during load.
- **App didn't show until alt-tab.** UE renders the whole time but grabs OS foreground on launch, so the shell stopped displaying it. The shell's foreground window is captured at module load and handed back after the window is hidden; the app now appears on launch without an alt-tab. Also keeps UE rendering while unfocused (`t.IdleWhenNotForeground=0`, set at module load).

## [0.4.3] - 2026-06-27

### Fixed
- Apps rendered **black** in every mode against runtimes with the CTS session-state contract (`DisplayXR/displayxr-runtime`#33): a graphics session no longer reaches FOCUSED at `xrBeginSession` — `READY→SYNCHRONIZED` fires on the first `xrBeginFrame`, and `SYNCHRONIZED→VISIBLE→FOCUSED` advances only via `xrPollEvent`. v0.4.2 began the session synchronously then stopped polling, so it stuck at SYNCHRONIZED → `xrWaitFrame` reported `shouldRender=false` → the compositor submitted empty frames forever. `CreateSessionWithGraphics` now **warms the session to VISIBLE/FOCUSED** (empty frame + event-drain loop) before the compositor thread starts, restoring the clean first-frame handshake. A new compositor-thread `PumpEvents()` drains lifecycle events (serialized with the frame calls; game-thread polling mid-frame deadlocks the in-process native compositor), and the editor preview gets the same warmup + per-tick drain. Event-drain loops now terminate on `== XR_SUCCESS` rather than `XR_SUCCEEDED` (`xrPollEvent` returns the positive `XR_EVENT_UNAVAILABLE` when the queue is empty, which `XR_SUCCEEDED` treats as success → infinite spin). Verified in-process on Leia hardware. (#21)

### Known issues
- Under the shell / forced-IPC, the session reaches FOCUSED and submits frames but content arrives black at the service compositor — a separate, UE-specific D3D12 IPC-swapchain issue (the native `cube_handle_d3d12_win` app renders fine over the same IPC path). Tracked as a follow-up.

## [0.4.2] - 2026-06-07

### Fixed
- Built apps / standalone games took several seconds for 3D mode and eye tracking to start: the game path created a bare (graphics-less) OpenXR session at module load, then destroyed and recreated it with the D3D12 + window binding at first viewport draw — paying the runtime's expensive session init twice. The session is now created once, with the graphics binding, and begun synchronously (the runtime posts READY at xrCreateSession), matching the editor preview's instant startup. Mac/Linux keep the bare-session path (the D3D12 compositor never runs there).

## [0.4.1] - 2026-06-06

### Added
- CI drift-guard: fails the lint workflow if the shared `displayxr::math` Kooima sources are re-vendored into the plugin instead of consumed via the `displayxr-common` submodule (#396 W5).

### Changed
- Atlas/screenshot capture restored to the runtime-owned `xrCaptureAtlasDXR` path (un-reverts the app-side RHI readback). The runtime bug that produced black/transparent and washed-out PNGs is fixed in `DisplayXR/displayxr-runtime#425` (opaque-alpha encode), so the EXT path from `ext-atlas-capture` is now the default again.
- Capture filenames adopt the runtime-owned suffix `<Project>-<N>_atlas_<viewCount>_<cols>x<rows>.png`: the plugin passes a bare `<Project>-<N>` prefix (no pre-baked layout tokens) and the runtime appends the layout, so the final name no longer duplicates it. Sequence numbering scans the `<Project>-<N>_atlas_*.png` names.
- ABI pin (`.displayxr-runtime-abi`) bumped to runtime `964277f` (the displayxr-runtime#432 merge): vendored `XR_DXR_atlas_capture.h` updated to SPEC_VERSION 2 (struct-identical to v1 — the bump documents the opaque-alpha encode and the layout-encoded filename suffix). Requires runtime ≥ v1.12.0 for correct (non-transparent) captures.

## [0.4.0] - 2026-06-05

### Changed
- Kooima math now comes from the shared [`displayxr-common`](https://github.com/DisplayXR/displayxr-common) `displayxr::math` library (v0.2.0), pinned as a git submodule at `Source/ThirdParty/displayxr-common` and compiled into `DisplayXRCore` and `DisplayXREditor` via `*_impl.c` shims. The vendored `Private/Native/{display3d_view,camera3d_view}.{c,h}` copies are deleted. Run `git submodule update --init` after pulling (the packaged release ZIP already contains the sources).
- `display3d_compute_views` call sites migrated to the superset API: ZDP-anchored `near_offset`/`far_offset` clip (inert here — UE rebuilds its own reverse-Z projection and only consumes `eye_display`) + `vulkan_flip_y=0` (matches the old no-flip behavior).
- Window-relative Kooima input-prep (window-center→display-center offset + screen-Y-down→eye-Y-up flip) in `DisplayXRDevice::ComputeViews` and `DisplayXRPreviewSession` replaced by the library's Layer 1 `display3d_resolve_window_rect()`; only the platform rect fetch stays plugin-side.
- CI: vendor-name guard now excludes verbatim-vendored third-party content (the runtime extension headers enforced byte-for-byte by `abi-guard`, and the `displayxr-common` submodule).

## [0.3.1] - 2026-06-04

### Added
- ABI-drift guard: OpenXR extension headers are now vendored verbatim from `displayxr-runtime` (pinned in `.displayxr-runtime-abi`), with a CI `abi-guard` job that fails on drift.

### Fixed
- Black-window regression on standalone/PIE caused by Win32 window-binding struct ABI drift (the runtime grew `transparentBackgroundEnabled` / `chromaKeyColor`).
- Crash on close (`EXCEPTION_ACCESS_VIOLATION`): the session was destroyed before its child space. Shutdown now destroys ViewSpace → Session → Instance in order.

### Changed
- Atlas/screenshot capture reverted to app-side RHI readback. The runtime `xrCaptureAtlasDXR` path washes out the D3D12/BGRA swapchain (runtime bug DisplayXR/displayxr-runtime#425); the EXT variant lives on branch `ext-atlas-capture`.

## [0.2.1] - 2026-05-07

### Fixed
- `EditorPreview`: real-time Kooima updates during window drag without 3D stutter.

### Changed
- `install-dev` skill: auto-mirror plugin to no-space root for spaced `PLUGIN_SRC`.
- README: added lint + license badges.
- CI: excluded `CHANGELOG.md` from vendor-name guard.
- Added `.github/CODEOWNERS` for sole-reviewer auto-request.

## [0.2.0] - 2026-04-29

### Added
- Atlas capture on 'I' key, exposed via console command and Blueprint API.
- App manifest pipeline for cook/stage (#5).
- Editor preview: native PIE path via `SViewport` stereo flag, gated by CVar; SHIFT+F1 dev shortcut; Phase 3/4 plumbing ported from LeiaUnrealSDK.
- `/install-dev` skill for plugin dev workflow (junctions plugin checkout into the test project, builds `DisplayXRTestEditor` before handoff).
- Window-relative rendering: Kooima, tile layout, and compositor `imageRect` now driven by the host window rather than display-fixed coordinates.
- Live Kooima updates during modal window drag.

### Fixed
- `PackageApp`: UE 5.7+ install path resolution, quoted UAT command, guarded redist step.
- Atlas capture: window-relative atlas dimensions and opaque alpha.
- `WndProc`: bypass UE's aspect-ratio constraint on `WM_SIZING` so the window can be freely resized.

### Changed
- Release skill: split `git push` chain into separate calls; flag benign `PackagePlugin` registry-probe noise.
- `chore`: gitignore Python bytecode (`__pycache__/`).
- `FDisplayXRDevice`: instrumented callbacks for PIE diagnosis.

## [0.1.1] - 2026-04-22

### Fixed
- `DisplayXREditor`: Initialize `LeftEyeRaw` / `RightEyeRaw` to `FVector::ZeroVector` in `FDisplayXRPreviewSession::RenderAndBlit` so the `IsNearlyZero` fallback check no longer reads uninitialized storage when `xrLocateViews` returns `ViewCount < 2`. Silences MSVC C4701.

## [0.1.0] - 2026-04-21

Initial tagged release of the DisplayXR Unreal plugin.

### Added
- Three plugin modules:
  - `DisplayXRCore` (Runtime, Win64/Mac/Android) — OpenXR pipeline integration, stereo rigs, Kooima asymmetric frustum projection driven by real-time eye positions from the DisplayXR runtime.
  - `DisplayXRMaterials` (Runtime, all platforms) — custom material expressions for stereoscopic rendering.
  - `DisplayXREditor` (Editor, Win64/Mac) — editor-side visualization and preview tooling.
- Two stereo rig modes: camera-centric (attach to an existing pawn camera) and display-centric (virtual display in the scene).
- Zero-copy atlas handoff — UE renders directly into the OpenXR swapchain.
- Engine pin: `EngineVersion` now set to `5.7.0` in `DisplayXR.uplugin`.
- Packaged-plugin ZIP distribution via GitHub Releases — consumers pin a version in `.displayxr-version` and fetch with the helper script in `displayxr-unreal-test`.
