// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#include "DisplayXRDebugCanvasLayers.h"
#include "Engine/TextureRenderTarget2D.h"
#include "TextureResource.h"
#include "RenderingThread.h"

uint32 FDisplayXRDebugCanvasLayers::CreateLayer(const FLayerDesc& InLayerDesc)
{
	check(IsInGameThread());
	const uint32 LayerId = NextLayerId++;
	FLayerDesc& Desc = Layers.Add(LayerId, InLayerDesc);
	Desc.Id = LayerId;
	UpdateRenderThreadTexture();
	return LayerId;
}

void FDisplayXRDebugCanvasLayers::DestroyLayer(uint32 LayerId)
{
	check(IsInGameThread());
	if (Layers.Remove(LayerId) > 0)
	{
		UpdateRenderThreadTexture();
	}
}

void FDisplayXRDebugCanvasLayers::SetLayerDesc(uint32 LayerId, const FLayerDesc& InLayerDesc)
{
	check(IsInGameThread());
	if (FLayerDesc* Desc = Layers.Find(LayerId))
	{
		*Desc = InLayerDesc;
		Desc->Id = LayerId;
		UpdateRenderThreadTexture();
	}
}

bool FDisplayXRDebugCanvasLayers::GetLayerDesc(uint32 LayerId, FLayerDesc& OutLayerDesc)
{
	check(IsInGameThread());
	if (const FLayerDesc* Desc = Layers.Find(LayerId))
	{
		OutLayerDesc = *Desc;
		return true;
	}
	return false;
}

void FDisplayXRDebugCanvasLayers::UpdateRenderThreadTexture()
{
	// The canvas texture's resource exists once FDebugCanvasDrawer has sized
	// it (BeginRenderingCanvas), so the layer's first frame may hand over null.
	// The drawer sets its layer's desc every frame, which picks it up next.
	FTextureRenderTargetResource* Resource = nullptr;
	for (const TPair<uint32, FLayerDesc>& Pair : Layers)
	{
		const FLayerDesc& Desc = Pair.Value;
		if ((Desc.Flags & LAYER_FLAG_DEBUG) && !(Desc.Flags & LAYER_FLAG_HIDDEN))
		{
			if (UTextureRenderTarget2D* Target = Cast<UTextureRenderTarget2D>(Desc.TextureObj.Get()))
			{
				Resource = Target->GameThread_GetRenderTargetResource();
				break;
			}
		}
	}

	// In game-thread order: FDebugCanvasDrawer releases the texture's resource
	// before it destroys the layer, and both are queued back to back, so no
	// frame composites a released resource.
	ENQUEUE_RENDER_COMMAND(DisplayXRDebugCanvasLayer)(
		[State = RenderState, Resource](FRHICommandListImmediate&)
		{
			State->Resource = Resource;
		});
}

FRHITexture* FDisplayXRDebugCanvasLayers::GetDebugCanvasTexture_RenderThread() const
{
	check(IsInRenderingThread());
	return RenderState->Resource ? RenderState->Resource->GetRenderTargetTexture().GetReference() : nullptr;
}
