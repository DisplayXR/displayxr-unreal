# DisplayXR Unreal Plugin — Documentation

Unreal Engine integration with the DisplayXR OpenXR runtime for eye-tracked 3D light field displays.

> **New here?** Start with the [Quick Start](./QuickStart.md) guide. Then read [Architecture.md](./Architecture.md) for the mental model.

## Quick Links

### Getting started
- [Quick Start](./QuickStart.md) — Install runtime → install plugin → open a project → press Play
- [Display Rig Setup](./DisplayRigSetup.md) — How to set up the pawn/camera rig for stereo 3D (camera rotation, input, display-centric vs camera-centric)
- [Mac Setup](./MacSetup.md) — macOS-specific quirks (OpenXR active-runtime switching, `.uplugin` dependencies)

### Architecture
- [Architecture](./Architecture.md) — One-page class hierarchy, ownership, per-frame data flow
- [Atlas Handoff](./AtlasHandoff.md) — Zero-copy UE → OpenXR swapchain (single-device D3D12, Acquire/Release handshake)
- [Instanced Stereo](./InstancedStereo.md) — `vr.InstancedStereo` with this plugin: what works, the UE 5.7 sky-light capture crash, the workaround the device applies
- [Eye Tracking](./EyeTracking.md) — Parallax pipeline: `xrLocateViews` → Kooima → per-view projection, coordinate conventions
- [Hand Tracking](./HandTracking.md) — `XR_EXT_hand_tracking` (Ultraleap) → `IHandTracker` / `GetHandTrackingState`; display-plane rebase, rig mapping, tracking → world, validation
- [Controller Input](./ControllerInput.md) — OpenXR actions for any input provider's controllers / styluses (`khr/simple_controller`, MX Ink stylus profile) → keys, motion sources, haptics; where the pen lands
- [ADRs](./adr/) — Decision records for load-bearing choices (direct runtime loading, zero-copy atlas, UE-native projection)

### Editor preview
- [Editor Preview](./EditorPreview.md) — Woven 3D inside the PIE viewport tab (Windows): how it works, Unity vs Unreal differences
- [Editor Preview: Native XR Path](./EditorPreviewNative.md) — The investigation that replaced the old `SceneCapture2D` preview with the in-tab one (historical; see also the [agent prompt](./EditorPreviewNative-AgentPrompt.md))

### Historical / planning
- [Compositor Integration](./CompositorIntegration.md) — Prior "separate device + IPC" compositor design (superseded by the single-device path; kept for context)
- [TODO](./TODO.md) — Outstanding work, parity with the Unity sibling, in-flight branches

## Reference Repositories

- **[dfattal/openxr-3d-display](https://github.com/dfattal/openxr-3d-display)** — The DisplayXR OpenXR runtime. Defines `XR_DXR_display_info`, window binding extensions, display processor interface.
- **[DisplayXR/displayxr-unity](https://github.com/DisplayXR/displayxr-unity)** — Unity sibling plugin. Shares the rig patterns; both consume `XR_DXR_view_rig` and vendor no view math.
