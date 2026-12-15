# Display Rig Setup

How to set up a pawn/camera rig for DisplayXR stereoscopic 3D in Unreal Engine.

## Quick Setup

1. Create a **Pawn** or **Character** Blueprint (e.g., `BP_DisplayRig`)
2. Add a **Camera Component** as the root or child of the root
3. **Enable `Use Pawn Control Rotation`** on the camera component — this is critical for mouse rotation to work
4. Optionally attach a `DisplayXRDisplay` or `DisplayXRCamera` component under the camera to control stereo tunables (with several cameras, one rig per camera; only the rig on the rendered camera is active)
5. Set your **Game Mode** to use this pawn as the Default Pawn Class

## Why Use Pawn Control Rotation

UE's stereo rendering pipeline reads the camera's `ViewInfo.Rotation` to build the view matrix. If the camera component doesn't inherit the controller's rotation (`bUsePawnControlRotation = false`), the view rotation stays at (0,0,0) regardless of mouse input.

**Symptom without it**: WASD keys move the camera and mouse drag changes WASD direction, but the rendered view never rotates.

**What happens under the hood**:
- Mouse input → `APlayerController::AddControllerYawInput/PitchInput` → controller rotation updates
- WASD movement reads `GetControlRotation()` for forward/right vectors → movement direction changes ✓
- Camera component with `bUsePawnControlRotation = false` → `ViewInfo.Rotation = (0,0,0)` always ✗
- Camera component with `bUsePawnControlRotation = true` → `ViewInfo.Rotation = controller rotation` ✓
- UE's `LocalPlayer::CalcSceneView` builds the view matrix from `ViewInfo.Rotation`

**The plugin reports "no head tracking" to UE**, so camera code takes the same paths it
would on a flat display: the game keeps owning camera placement and only the per-eye
offset comes from the stereo device. A camera component that asks
`UCameraComponent::IsXRHeadTrackedCamera()` therefore gets `false` and keeps its own view
calculation — components that branch on it often discard theirs, which would strand the
view at the world origin and stop control rotation from reaching it. Set
`vr.HeadTracking.bEnforced 1` if you want the head-tracked paths anyway.

## Display-Centric vs Camera-Centric

The stereo mode depends on which component is on the rig:

| Component | Mode | Use case |
|-----------|------|----------|
| `DisplayXRDisplay` | Display-centric (`bCameraCentric=false`) | Fixed display, viewer moves around it |
| `DisplayXRCamera` | Camera-centric (`bCameraCentric=true`) | FPS-style, camera moves through scene |
| Neither | Display-centric (default) | Tunables use defaults |

Both modes require `Use Pawn Control Rotation = true` on the camera for mouse rotation to work.

### Camera-centric depth and the convergence distance

The camera rig's depth gain is `f = metersToVirtual × InvConvergenceDistance × N`, where `N` is the display's nominal viewing distance ([`XR_DXR_view_rig` §3](https://github.com/DisplayXR/displayxr-runtime/blob/main/docs/specs/extensions/XR_DXR_view_rig.md#3-camera-rig-gain-meterstovirtual-convergencediopters-and-verticalfov-2422)). Disparity and head-motion parallax are both multiplied by `f`, and `f = 1` matches the physical display.

- **`bScaleDepthWithConvergence` off:** `metersToVirtual = 1`, so `f = InvConvergenceDistance × N`. Depth fades as the convergence plane moves away: about 0.6 at 1 m and 0.06 at 10 m on a display viewed from 0.6 m.
- **On (default, as in the Unity plug-in):** `metersToVirtual = 1 / (InvConvergenceDistance × N)`, so `f = 1` at any convergence distance. The nominal eye then sits `metersToVirtual ×` its height above the canvas centre, so at a far convergence the view looks down at the true viewing angle. To keep the nominal eye on the camera axis instead, use `DisplayXRDisplay`.

## Minimal Example (no custom component)

If you don't add a `DisplayXRDisplay` or `DisplayXRCamera` component, the plugin uses default tunables (display-centric, all factors = 1.0). This is sufficient for basic testing:

1. Create a Pawn Blueprint
2. Add a Camera Component with `Use Pawn Control Rotation = true`
3. Add a Floating Pawn Movement component (for WASD)
4. Set as Default Pawn in your Game Mode
5. Run — you get 3D output with parallax and mouse rotation

## Input Setup

The default pawn needs input bindings for mouse look and WASD movement. If using Enhanced Input, ensure your Input Mapping Context includes:
- **Mouse X/Y** → `AddControllerYawInput` / `AddControllerPitchInput`
- **WASD** → movement via `AddMovementInput`

The default `ADefaultPawn` class has these built-in. Custom pawns need to set them up explicitly.
