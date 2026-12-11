# DisplayXR Compositor Integration (Phase 2)

## Current State (Phase 1 — Working)

UE renders an atlas directly to the backbuffer via IStereoRendering:
- `GetDesiredNumberOfViews(true)` → **always 2**. The plugin begins its session
  on `XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO`, which is exactly two views and
  under which `xrEndFrame` refuses a projection layer with `viewCount > 2`. See
  *[Views vs tiles](#views-vs-tiles)* below.
- `AdjustViewRect` → tiles placed per ViewConfig, which is the tile grid and
  view scale of the ACTIVE rendering mode as the runtime enumerates it. Since
  runtime ADR-065 a display has two modes, 0 = 2D (1×1) and 1 = 3D, whose
  layout depends on the driver's 3D kind (2×1 at 0.5×0.5, a 2×2 grid, ...).
  The session starts in whichever mode the runtime reports active and follows
  `XrEventDataRenderingModeChangedDXR`, so a switch made outside the game (V,
  the shell, the Dashboard) is followed too.
- `GetStereoProjectionMatrix` → Kooima off-axis projection per view
- `CalculateStereoViewOffset` → per-view eye displacement
- Display: 3840×2160 physical pixels, atlas 3840×1080 (top half)

The atlas is visible on screen but NOT interlaced/weaved — the compositor
is not connected.

## Views vs tiles

Two counts live in `FDisplayXRViewConfig` and they are not the same thing:

| | accessor | source | what it drives |
|---|---|---|---|
| **tiles** | `GetTileCount()` (`TileColumns × TileRows`) | the runtime's active rendering mode (`xrEnumerateDisplayRenderingModesDXR`) | atlas sizing, `AdjustViewRect` placement, the IPC copy's source offsets |
| **views** | `GetSubmittedViewCount()` | clamped to `DisplayXRMaxSubmittedViews` = **2** | `XrCompositionLayerProjection::viewCount`, `CachedViews`, the array swapchain's slices |

**The plugin submits exactly 2 views.** That is the contract of
`XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO`, the type it begins its session and
locates views with: the runtime reports 2 views under it and `xrEndFrame`
returns `XR_ERROR_VALIDATION_FAILURE` for a projection layer with more. In a
1-tile 2D mode only view 0 carries content, and view 1 repeats it (pose, fov and
image rect); the runtime uses view 0 alone there. It used to submit a single
view, which the runtime accepts only while a 1-view mode is active.

**Each frame is submitted with the layout it was rendered in.** The compositor
thread pumps the runtime's events, so a 2D/3D switch can land while a frame
drawn in the old layout is still in flight. The render thread records each
frame's layout (`FDisplayXRFrameLayout`: views with content and their rects,
from the frame's own view family and the mode it was set up in) and hands it
over with the released image; `xrEndFrame` and the IPC copy use it instead of
the live view config. Before, such a frame went out with the new mode's rects:
3D to 2D showed the side-by-side atlas as one flat image for a frame. Now the
last 3D frame shows its left view in 2D, and the last 2D frame shows flat in 3D.

**A rendering mode with more than two tiles is not an error, and costs no
capability today.** The plugin's content has only ever been two views
(`FDisplayXRSession::GetViewData` answers for index 0 and 1 and returns false
beyond), so on such a mode UE paints **tiles 0 and 1 of the mode's grid** and
the runtime's *under-submit contract* composites the frame — a short submission
is clamped to the mode's recipe, never the reverse. No display that ships has a
mode above two views; the only one that exists is the runtime's `sim_display`
opt-in Quad. See the runtime's
[view-configuration model](https://github.com/DisplayXR/displayxr-runtime/blob/main/docs/reference/view-configuration-model.md).

**Genuine N-view rendering is future work.** It is not a matter of raising the
clamp: the plugin would have to enumerate and begin on
`XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR` (`XR_DXR_display_info` spec
v19), locate with that type, extend `GetViewData` past index 1 to produce more
than two eyes of content, and size the IPC array swapchain N slices wide instead
of 2. Tracked in [`TODO.md`](./TODO.md).

## What's Needed for Weaved Output

The DisplayXR compositor reads from an **OpenXR swapchain**, not from HWND
capture. The atlas must be submitted via `xrEndFrame` with a
`XrCompositionLayerProjection` referencing a swapchain.

### Architecture (from Unity plugin reference)

```
UE renders atlas to backbuffer
    │
    ▼  (GPU copy per frame)
OpenXR swapchain image (atlas texture)
    │
    ▼  xrEndFrame with XrCompositionLayerProjection
DisplayXR compositor (in-process)
    │
    ▼  interlacing / weaving
3D display output via child window
```

### Key Components

1. **Load runtime directly** (not via openxr_loader.dll → IPC client)
   - Use `xrNegotiateLoaderRuntimeInterface` to get `xrGetInstanceProcAddr`
   - Load the runtime DLL from the path in `XR_RUNTIME_JSON`
   - This gives the in-process compositor, not the IPC service client

2. **Child window overlay**
   - Cannot create two D3D12 swap chains on the same HWND
   - Create a transparent child window on UE's game window
   - The compositor outputs to this child window
   - Unity does this via `displayxr_get_app_main_view()`

3. **OpenXR swapchain**
   - Create `XrSwapchain` at atlas dimensions (e.g., 3840×1080)
   - Each frame: acquire image → GPU copy atlas from UE backbuffer → release
   - Format: `DXGI_FORMAT_R8G8B8A8_UNORM_SRGB` or matching UE's backbuffer

4. **Frame submission**
   - `xrWaitFrame` → `xrBeginFrame` → render → `xrEndFrame`
   - Submit `XrCompositionLayerProjection` with views referencing atlas tiles
   - Each view's `subImage.imageRect` = tile position within atlas
   - Must run on a thread that can block (xrWaitFrame blocks for vsync)

5. **D3D graphics binding**
   - Session needs `XrGraphicsBindingD3D12KHR` with UE's device + queue
   - Must call `xrGetD3D12GraphicsRequirementsKHR` before session creation

### Implementation Plan

1. **FDisplayXRCompositor class** — owns the compositor lifecycle:
   - Loads runtime DLL directly (negotiate pattern)
   - Creates child window on UE's game window
   - Creates XrSession with D3D12 binding + Win32 window binding
   - Creates XrSwapchain at atlas dimensions
   - Per-frame: copies atlas → submits via xrEndFrame

2. **Integration with FDisplayXRDevice**:
   - `UpdateViewport` → creates compositor when HWND is available
   - `RenderTexture_RenderThread` or post-render callback → triggers atlas copy
   - Compositor runs its frame loop (possibly on a separate thread)

3. **Threading considerations**:
   - `xrWaitFrame` blocks — cannot run on UE game thread
   - Options: dedicated compositor thread, or skip xrWaitFrame and accept tearing
   - Unity plugin hooks into the engine's frame submission, not a separate thread

### Reference Code

- **Unity plugin**: `C:\Users\Sparks i7 3080\Documents\GitHub\unity-3d-display\native~\`
  - `displayxr_standalone.cpp` — runtime loading, session creation
  - `displayxr_d3d11_backend.cpp` — atlas composition into swapchain
  - `displayxr_hooks.cpp` — xrEndFrame interception, layer patching
  - `displayxr_win32.h/.c` — child window creation
- **Test app**: `C:\Users\Sparks i7 3080\Documents\GitHub\openxr-3d-display\test_apps\cube_handle_d3d12_win\`
  - `xr_session.cpp` — session creation with D3D12 + Win32 binding
  - `main.cpp` — frame loop, layer submission
- **Extension docs**: `C:\Users\Sparks i7 3080\Documents\GitHub\openxr-3d-display\docs\specs\`

### Current Session Status

The session CAN be created with D3D12 binding (verified working):
```
D3D12 graphics requirements queried (minFeatureLevel=45056)
Creating session with D3D12 device=... queue=... hwnd=...
Mode[0] '2D' views=1 scale=1.00x1.00 tiles=1x1 viewPx=3840x2160 hw3D=0
Mode[1] '3D' views=2 scale=0.50x0.50 tiles=2x1 viewPx=1920x1080 hw3D=1
Session created with graphics binding
Session running
```

But this uses the IPC client (DisplayXRClient.dll via openxr_loader.dll).
For weaving, need the in-process compositor loaded directly.
