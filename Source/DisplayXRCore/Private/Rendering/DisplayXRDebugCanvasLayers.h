// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "IStereoLayers.h"

class FRHITexture;
class FTextureRenderTargetResource;

/**
 * Stereo layers that only hand UE's debug canvas to the per-eye UI path (#69).
 *
 * UE draws the debug canvas (AddOnScreenDebugMessage, stat text, the console)
 * through the stereo device's IStereoLayers whenever it has one
 * (FDebugCanvasDrawer::InitDebugCanvas): it renders the canvas into its own
 * texture, with alpha, and registers that texture as a LAYER_FLAG_DEBUG layer.
 * UE's default layers draw it as a face-locked quad 1 m in front of the
 * camera, which floats in front of a 3D display. These layers only record the
 * layer; the device composites its texture flat into every eye tile, on top of
 * the window UI (FDisplayXRDevice::RenderTexture_RenderThread).
 *
 * Other layers (UStereoLayerComponent, the XR loading screen) are kept so UE's
 * bookkeeping works, but not drawn.
 *
 * Layer calls come from the game thread. The texture for the render thread is
 * handed over in render commands, in game-thread order.
 */
class FDisplayXRDebugCanvasLayers : public IStereoLayers
{
public:
	// --- IStereoLayers ---
	virtual uint32 CreateLayer(const FLayerDesc& InLayerDesc) override;
	virtual void DestroyLayer(uint32 LayerId) override;
	virtual void SetLayerDesc(uint32 LayerId, const FLayerDesc& InLayerDesc) override;
	virtual bool GetLayerDesc(uint32 LayerId, FLayerDesc& OutLayerDesc) override;
	virtual void MarkTextureForUpdate(uint32 LayerId) override {}

	/** Render thread: this frame's debug canvas texture (premultiplied alpha), or null. */
	FRHITexture* GetDebugCanvasTexture_RenderThread() const;

private:
	/** Game thread: find the visible debug layer and hand its texture to the render thread. */
	void UpdateRenderThreadTexture();

	TMap<uint32, FLayerDesc> Layers;
	uint32 NextLayerId = 1;

	// Render-thread side, held by the render commands, not by `this`.
	struct FRenderState
	{
		FTextureRenderTargetResource* Resource = nullptr;
	};
	TSharedRef<FRenderState, ESPMode::ThreadSafe> RenderState = MakeShared<FRenderState, ESPMode::ThreadSafe>();
};
