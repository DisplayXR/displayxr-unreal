# DisplayXR — Unreal Plugin

[![lint](https://github.com/DisplayXR/displayxr-unreal/actions/workflows/lint.yml/badge.svg)](https://github.com/DisplayXR/displayxr-unreal/actions/workflows/lint.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache--2.0-blue.svg)](LICENSE)

Unreal Engine plugin for rendering on eye-tracked 3D light field displays via the DisplayXR OpenXR runtime. Works with any OpenXR-compatible 3D display.

## Table of Contents

- [Overview](#overview)
- [Requirements](#requirements)
- [Installing the Plugin](#installing-the-plugin)
- [Scene Setup](#scene-setup)
  - [Camera-Centric Mode](#camera-centric-mode)
  - [Display-Centric Mode](#display-centric-mode)
- [Building Your App](#building-your-app)
- [Documentation](#documentation)
- [Related Repositories](#related-repositories)

> **New to the plugin?** Start with the [Display Rig Setup guide](Docs/DisplayXR/DisplayRigSetup.md) — it covers the pawn and camera configuration needed for stereo 3D, plus the differences between the two rig modes. For outstanding work and planned parity with the Unity sibling plugin, see [TODO](Docs/DisplayXR/TODO.md).

---

## Overview

The plugin hooks into Unreal's OpenXR pipeline to provide:

- **Eye-tracked stereo rendering** — Kooima asymmetric frustum projection driven by real-time eye positions from the DisplayXR runtime
- **Two stereo rig modes** — camera-centric (the camera moves through the scene) or display-centric (the camera is the display plane and the viewer moves around it)
- **Atlas handoff** — UE's stereo atlas is handed to the OpenXR swapchain each frame, with the window's 2D UI composited into every eye (see [AtlasHandoff](Docs/DisplayXR/AtlasHandoff.md), [UICompositing](Docs/DisplayXR/UICompositing.md))
- **Editor preview** — pressing Play shows the runtime's woven 3D output inside the PIE viewport tab (Windows; see [EditorPreview](Docs/DisplayXR/EditorPreview.md))

One unified session loads the DisplayXR OpenXR runtime directly; UE's `OpenXR` plugin is **not** a dependency. Platform differences (Windows D3D12 today; macOS Metal and Android Vulkan are not done yet) live inside the session and compositor, not in a product-level compile flag. See [Architecture.md](Docs/DisplayXR/Architecture.md) for the full picture.

## Requirements

- Unreal Engine 5.7 (the plugin declares `"EngineVersion": "5.7.0"`; older engines will refuse to load it without a rebuild). It also builds on UE 5.8: package it with `Scripts\PackagePlugin.bat 5.8`.
- DisplayXR OpenXR runtime installed (see [displayxr-runtime](https://github.com/DisplayXR/displayxr-runtime))
- Windows (Win64) target. macOS and Android are not supported yet: the macOS compositor path is a stub and there is no Android session code. `DisplayXR.uplugin` still lists both for that work; see [TODO](Docs/DisplayXR/TODO.md) §4.
- Windows: UE must run the **D3D12** RHI. On an adapter that only reaches SM5 (for example some Intel UHD iGPUs), UE falls back to D3D11 unless the project also cooks SM5 shaders for D3D12; the plug-in then refuses with a warning and no DisplayXR session starts. Keep `+D3D12TargetedShaderFormats=PCD3D_SM5` under `[/Script/WindowsTargetPlatform.WindowsTargetSettings]` in `Config/DefaultEngine.ini` (it is UE's default) to support such adapters.
- Visual Studio (Windows) or Xcode (macOS) matching your UE version

## Installing the Plugin

1. Create a UE project (or open an existing one).
2. Make a `Plugins` folder next to the `.uproject` if one doesn't exist.
3. Clone this repository to `Plugins/DisplayXR`.
4. Regenerate project files and build the project from your IDE.

## Scene Setup

### Camera-Centric Mode

Attach a `UDisplayXRCamera` component under your pawn's camera. Set `IpdFactor`, `ParallaxFactor`, and `InvConvergenceDistance` as desired. The rig follows the camera.

### Display-Centric Mode

Attach a `UDisplayXRDisplay` component under the camera. The camera transform is the display plane — the viewer moves around it — so there is no separate display actor to place. With several cameras on one pawn, attach one rig under each camera; only the rig on the camera being rendered from is active.

See [DisplayRigSetup](Docs/DisplayXR/DisplayRigSetup.md) for the full walkthrough.

## Building Your App

Use the provided script to package the plugin against a target UE version:

```
Scripts\PackagePlugin.bat 5.6
```

Output lands in `Packages/DisplayXR_<version>/`. Drop the packaged plugin into your shipping project's `Plugins/` folder.

For per-project builds, use UAT directly (see `Scripts/PackageApp.py` for a reference invocation).

### App manifest (launcher listing)

DisplayXR workspace controllers such as the DisplayXR Shell list an app through its `.displayxr.json` manifest ([spec](https://github.com/DisplayXR/displayxr-runtime/blob/main/docs/specs/runtime/displayxr-app-manifest.md)). Set it in **Project Settings → Plugins → DisplayXR Manifest**. The values are saved in `Config/DefaultEditor.ini` and the icons are exported to `Config/DisplayXR/` (checked out or marked for add when source control is on in the editor). Commit both.

Every Win64 package (editor Package Project or RunUAT BuildCookRun) then contains `<Project>/Binaries/Win64/<Exe>.displayxr.json` next to the game exe, with the project name as its `id` (lowercase letters, digits and `-`). Point launchers and installers at that exe, not at the launcher exe at the package root.

That file alone does not get a package listed in the Shell: the Shell reads sidecars only in its own folders, and a package can be anywhere. To list one, register it:

- `python Scripts/RegisterApp.py <packaged folder>` writes `%LOCALAPPDATA%\DisplayXR\apps\<Exe>.displayxr.json` with `exe_path` set, plus its icons. Development and Shipping builds get separate entries. If that file already points at another copy of the exe that still exists, it is left alone unless you add `--force`.
- `Scripts/PackageApp.py` runs this after packaging when *Register With DisplayXR* is on in the manifest settings (off by default).
- An installer can write the same file, to `%LOCALAPPDATA%\DisplayXR\apps\` or `%ProgramData%\DisplayXR\apps\`.

## Documentation

In-depth docs live in [Docs/DisplayXR/](Docs/DisplayXR/):

- [QuickStart](Docs/DisplayXR/QuickStart.md) — install runtime → install plugin → press Play
- [Architecture](Docs/DisplayXR/Architecture.md) — one-page class hierarchy, ownership, per-frame flow
- [AtlasHandoff](Docs/DisplayXR/AtlasHandoff.md) — UE → OpenXR swapchain pipeline (zero-copy flow and the swapchain contract)
- [DisplayRigSetup](Docs/DisplayXR/DisplayRigSetup.md) — pawn/camera rig configuration, input, rig modes
- [UICompositing](Docs/DisplayXR/UICompositing.md) — how 2D UI (UMG/Slate) reaches both eyes at the screen plane
- [InstancedStereo](Docs/DisplayXR/InstancedStereo.md) — `vr.InstancedStereo` support, the UE 5.7 sky-light capture crash and the plugin's workaround
- [EditorPreview](Docs/DisplayXR/EditorPreview.md) — woven 3D preview inside the PIE viewport tab (Windows)
- [EditorPreviewNative](Docs/DisplayXR/EditorPreviewNative.md) — the investigation that led to it (historical)
- [EyeTracking](Docs/DisplayXR/EyeTracking.md) — `xrLocateViews` → Kooima → per-view projection pipeline
- [HandTracking](Docs/DisplayXR/HandTracking.md) — Ultraleap / `XR_EXT_hand_tracking` joints as UE's `IHandTracker`; spaces, rig mapping, validation steps
- [ControllerInput](Docs/DisplayXR/ControllerInput.md) — controllers and styluses from any DisplayXR input provider as Enhanced Input keys, motion-controller sources (incl. a stylus tip) and haptics
- [MacSetup](Docs/DisplayXR/MacSetup.md) — macOS-specific setup quirks
- [CompositorIntegration](Docs/DisplayXR/CompositorIntegration.md) — prior compositor design (historical)
- [ADRs](Docs/DisplayXR/adr/) — decision records for load-bearing architectural choices
- [TODO](Docs/DisplayXR/TODO.md) — outstanding work, parity items, in-flight branches

## Related Repositories

- **[DisplayXR/displayxr-runtime](https://github.com/DisplayXR/displayxr-runtime)** — DisplayXR OpenXR runtime. Extensions: `XR_DXR_display_info`, `XR_DXR_win32_window_binding`, `XR_DXR_cocoa_window_binding`.
- **[DisplayXR/displayxr-unreal-test](https://github.com/DisplayXR/displayxr-unreal-test)** — test project: fetches a pinned plugin release; `SimpleCube` map with camera-rig and display-rig Blueprints.
- **[DisplayXR/displayxr-unity](https://github.com/DisplayXR/displayxr-unity)** — Unity sibling plugin. Reference implementation for rig patterns and editor preview; both plugins consume `XR_DXR_view_rig` and vendor no view math.
