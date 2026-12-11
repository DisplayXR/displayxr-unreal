// Copyright 2025-2026, DisplayXR contributors
// SPDX-License-Identifier: Apache-2.0

#include "DisplayXREvents.h"
#include "Async/Async.h"
#include "Engine/Engine.h"

namespace
{
	UDisplayXREventsSubsystem* GetEventsSubsystem()
	{
		return GEngine ? GEngine->GetEngineSubsystem<UDisplayXREventsSubsystem>() : nullptr;
	}
}

void UDisplayXREventsSubsystem::BroadcastDisplayModeChanged(bool bMode3D)
{
	// PumpEvents runs on the compositor thread; Blueprint delegates fire on the game thread.
	AsyncTask(ENamedThreads::GameThread, [bMode3D]()
	{
		if (UDisplayXREventsSubsystem* S = GetEventsSubsystem())
		{
			S->OnDisplayModeChanged.Broadcast(bMode3D);
		}
	});
}

void UDisplayXREventsSubsystem::BroadcastDisplayModeRequestDenied(bool bRequested3D, EDisplayXRModeDenialReason Reason)
{
	AsyncTask(ENamedThreads::GameThread, [bRequested3D, Reason]()
	{
		if (UDisplayXREventsSubsystem* S = GetEventsSubsystem())
		{
			S->OnDisplayModeRequestDenied.Broadcast(bRequested3D, Reason);
		}
	});
}

EDisplayXRModeDenialReason UDisplayXREventsSubsystem::ReasonFromRuntime(int32 RuntimeReason)
{
	// XrDisplayModeDenialReasonDXR (XR_DXR_display_info v17).
	switch (RuntimeReason)
	{
	case 1: return EDisplayXRModeDenialReason::WorkspaceOwnsMode;
	case 2: return EDisplayXRModeDenialReason::NotFocused;
	case 3: return EDisplayXRModeDenialReason::NoDisplayProcessor;
	case 4: return EDisplayXRModeDenialReason::DisplayProcessorRejected;
	case 5: return EDisplayXRModeDenialReason::RelayOwnsMode;
	default: return EDisplayXRModeDenialReason::Unknown;
	}
}
